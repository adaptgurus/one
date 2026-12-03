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
    attr_reader :reply
    def initialize(response)
        @response = response
    end
    def do_action(*_args, **_kwargs)
        ['SUCCESS', @response]
    end
    def log(*_args); end
    def send_message(*args)
        @reply = args
    end
end

class FixtureNetwork
    attr_reader :parameters
    def initialize(status)
        @status = status
    end
    def do_action(_id, _action, parameters:, stdin:)
        @parameters = parameters
        [@status, 'network-post']
    end
end

def check(condition)
    raise 'protected native driver receipt regression' unless condition
end

def exercise(attempt, response, network_status = 'SUCCESS')
    driver = FixtureDriver.new(response)
    network = FixtureNetwork.new(network_status)
    action = VmmAction.allocate
    action.instance_variable_set(:@main_action, :deploy)
    action.instance_variable_set(:@id, 1)
    action.instance_variable_set(:@vmm, driver)
    action.instance_variable_set(:@vnm_src, network)
    action.instance_variable_set(:@xml_data, '<fixture/>')
    action.instance_variable_set(:@data, {host: 'fixture', protected_launch_attempt: attempt})
    action.run([
        {driver: :vmm, action: :deploy, stdin: '<fixture/>'},
        {driver: :vnm, action: :post, parameters: [:deploy_info, :host]}
    ])
    [driver.reply, network.parameters]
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
puts 'NATIVE_DRIVER_RECEIPT_REGRESSION_PASS'
