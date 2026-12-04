# Exercise the exact native VmmAction implementation without starting the
# driver, SSH, a VM or a network. All effect ports below are local stubs.
source = File.expand_path('../../vmm_mad/exec/one_vmm_exec.rb', __dir__)
# The test directory is src/vm/tests, so ../../ resolves to src.
text = File.read(source)
start = text.index("class VmmAction\n")
stop = text.index("\n# The main class for the Sh driver", start)
raise 'VmmAction source not found' unless start && stop
eval(text[start...stop], TOPLEVEL_BINDING, source)

module DriverExecHelper
    RESULT = {success: 'SUCCESS', failure: 'FAILURE'}.freeze
    def self.failed?(result)
        result != RESULT[:success]
    end
end

module VirtualMachineDriver
    ACTION = {deploy: 'DEPLOY'}.freeze
end

class FixtureDriver
    attr_reader :reply, :calls
    def initialize(response, final_response)
        @response = response
        @final_response = final_response
        @calls = []
    end
    def do_action(*args, **_kwargs)
        @calls << args[3]
        ['SUCCESS', args[3] == :launch_receipt ? @final_response : @response]
    end
    def log(*_args); end
    def send_message(*args)
        @reply = args
    end
end

class FixtureNetwork
    attr_reader :parameters, :calls
    def initialize(status)
        @status = status
        @calls = []
    end
    def do_action(_id, _action, parameters:, stdin:)
        @parameters = parameters
        @calls << _action
        [@status, 'network-post']
    end
end

def check(condition)
    raise 'protected native driver receipt regression' unless condition
end

def exercise(attempt, response, network_status = 'SUCCESS', final_response = response, reconcile = false, omit_final = false)
    driver = FixtureDriver.new(response, final_response)
    network = FixtureNetwork.new(network_status)
    action = VmmAction.allocate
    action.instance_variable_set(:@main_action, :deploy)
    action.instance_variable_set(:@id, 1)
    action.instance_variable_set(:@vmm, driver)
    action.instance_variable_set(:@vnm_src, network)
    action.instance_variable_set(:@xml_data, '<fixture/>')
    action.instance_variable_set(:@data, {host: 'fixture', protected_launch_attempt: attempt})
    rollback = [{driver: :vmm, action: :cancel}, {driver: :vnm, action: :clean}]
    steps = reconcile ? [] : [
        {driver: :vmm, action: :deploy, stdin: '<fixture/>', fail_actions: rollback},
        {driver: :vnm, action: :post, parameters: [:deploy_info, :host], fail_actions: rollback}
    ]
    steps << {driver: :vmm, action: :launch_receipt} if attempt && !omit_final
    action.run(steps)
    [driver.reply, network.parameters, driver.calls, network.calls]
end

attempt = 'aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee'
uuid = '11111111-2222-3333-4444-555555555555'
receipt = "#{uuid} LS_NATIVE_LAUNCH_VERIFIED #{attempt}"
reply, args = exercise(attempt, receipt)
check(reply == ['DEPLOY', 'SUCCESS', 1, receipt])
check(args == "'#{uuid}' 'fixture'")
reply, args = exercise(attempt, uuid)
check(reply[1] == 'FAILURE' && args.nil?)
reply, args = exercise(attempt, "#{uuid} LS_NATIVE_LAUNCH_VERIFIED #{uuid}")
check(reply[1] == 'FAILURE' && args.nil?)
reply, args = exercise(attempt, receipt + ' extra')
check(reply[1] == 'FAILURE' && args.nil?)
reply, args = exercise(attempt, receipt, 'FAILURE')
check(reply[1] == 'FAILURE' && reply[3] != receipt)
reply, args = exercise(nil, uuid)
check(reply == ['DEPLOY', 'SUCCESS', 1, uuid] && args == "'#{uuid}' 'fixture'")
reply, _, calls, network_calls = exercise(attempt, receipt, 'FAILURE')
check(reply[1] == 'FAILURE' && calls == [:deploy] && network_calls == [:post])
reply, _, calls, network_calls = exercise(attempt, receipt, 'SUCCESS', uuid)
check(reply[1] == 'FAILURE' && calls == [:deploy, :launch_receipt] && network_calls == [:post])
reply, _, calls, network_calls = exercise(attempt, receipt, 'SUCCESS', receipt, true)
check(reply == ['DEPLOY', 'SUCCESS', 1, receipt] && calls == [:launch_receipt] && network_calls.empty?)
reply, _, calls, network_calls = exercise(attempt, receipt, 'SUCCESS', receipt, false, true)
check(reply[1] == 'FAILURE' && calls == [:deploy] && network_calls == [:post])

# Exercise the original ExecDriver#deploy routing with a stubbed action plan.
# READ must not enter the ordinary pre-boot/deployment sequence even when
# the controller-local deployment file is unavailable after a restart.
require 'rexml/document'
class FixtureExec
    ACTION = VirtualMachineDriver::ACTION
    RESULT = DriverExecHelper::RESULT
    attr_reader :reply
    def initialize(xml)
        @hypervisor = 'kvm'
        @xml = REXML::Document.new(xml).root
    end
    def decode(_message)
        @xml
    end
    def action_is_local?(_action)
        false
    end
    def send_message(*args)
        @reply = args
    end
end
deploy_start = text.index("    def deploy(id, drv_message)\n")
deploy_end = text.index("\n    #\n    # SHUTDOWN action", deploy_start)
check(deploy_start && deploy_end)
FixtureExec.class_eval(text[deploy_start...deploy_end], source)
fixture_plan = Struct.new(:data, :steps) do
    def run(steps)
        self.steps = steps
    end
end
plan = fixture_plan.new({protected_launch_attempt: attempt, remote_dfile: '/fixture/deployment.1'}, nil)
VmmAction.define_singleton_method(:new) { |*_args| plan }
driver = FixtureExec.new('<VMM_DRIVER_ACTION_DATA><LS_RECONCILE_LAUNCH>YES</LS_RECONCILE_LAUNCH><VM/></VMM_DRIVER_ACTION_DATA>')
driver.deploy(1, 'fixture')
check(plan.steps.length == 1)
step = plan.steps.first
check(step[:driver] == :vmm && step[:action] == :launch_receipt &&
      step[:parameters] == [:remote_dfile, 'READ', :protected_launch_attempt, ''] &&
      step[:no_extra_params] && !step[:fail_actions])
plan.steps = nil
driver = FixtureExec.new('<VMM_DRIVER_ACTION_DATA><LS_RECONCILE_LAUNCH>NO</LS_RECONCILE_LAUNCH><VM/></VMM_DRIVER_ACTION_DATA>')
driver.deploy(1, 'fixture')
check(driver.reply[1] == 'FAILURE' && plan.steps.nil?)
puts 'NATIVE_DRIVER_RECEIPT_REGRESSION_PASS'
