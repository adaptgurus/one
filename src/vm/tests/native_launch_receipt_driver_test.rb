# Exercise the actual VmmAction implementation and original protected_effect
# argument resolver. Only external SSH/native/network effect ports are stubs.
require 'rexml/document'
require 'shellwords'
require 'digest'
require 'tmpdir'
require 'fileutils'
source = File.expand_path('../../vmm_mad/exec/one_vmm_exec.rb', __dir__)
text = File.read(source)
start = text.index("class VmmAction\n")
stop = text.index("\n# The main class for the Sh driver", start)
raise 'VmmAction source not found' unless start && stop
eval(text[start...stop], TOPLEVEL_BINDING, source)

module DriverExecHelper
    RESULT = {success: 'SUCCESS', failure: 'FAILURE'}.freeze
    def self.failed?(result); result != RESULT[:success]; end
end
module VirtualMachineDriver
    ACTION = {deploy: 'DEPLOY'}.freeze
end
class FixtureDriver
    attr_reader :reply, :calls, :checks, :local_scripts_path
    def initialize(path, response, final_response, reachable)
        @local_scripts_path, @response, @final_response, @reachable = path, response, final_response, reachable
        @calls, @checks = [], []
    end
    def hypervisor; 'kvm'; end
    def action_is_local?(_action); false; end
    def do_action(parameters, _id, host, action, **kwargs)
        args = Shellwords.split(parameters)
        if action == :ccv1_lifecycle
            if args[0] == 'check'
                @checks << args
                return @reachable ? ['SUCCESS', 'CCV1_REMOTE_READY'] : ['FAILURE', 'fixture-unreachable']
            end
            raise 'unqualified original entrypoint' unless args.shift == 'execute'
            action = args.shift.to_sym
            bundle = args.shift(VmmAction::PROTECTED_REMOTE_FILES.length)
            raise 'missing actual candidate hashes' unless bundle.all? { |pin| pin.match?(/\A[0-9a-f]{64}\z/) }
        end
        @calls << {action: action, args: args, host: host, stdin: kwargs[:stdin], no_extra: kwargs[:no_extra_params]}
        ['SUCCESS', action == :launch_receipt ? @final_response : @response]
    end
    def log(*_args); end
    def send_message(*args); @reply = args; end
end
class FixtureNetwork
    attr_reader :parameters, :calls
    def initialize(status); @status, @calls = status, []; end
    def do_action(_id, action, parameters:, stdin:)
        @parameters = parameters
        @calls << action
        [@status, 'network-post']
    end
end
def check(condition, message = 'joined protected driver receipt regression')
    raise message unless condition
end
ATTEMPT = 'aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee'
UUID = '11111111-2222-3333-4444-555555555555'
GENERATION = 'CCV2:0:7:100:1:DEPLOY'
RECEIPT = "#{GENERATION} #{UUID} LS_NATIVE_LAUNCH_VERIFIED #{ATTEMPT}"

def exercise(path, response, final_response: response, network_status: 'SUCCESS', reconcile: false,
             omit_final: false, ordinary: false, reachable: true, action_status: 'PENDING', ticket: true)
    driver = FixtureDriver.new(path, response, final_response, reachable)
    network = FixtureNetwork.new(network_status)
    claim = ordinary ? '' : "<CONFIDENTIAL_NATIVE_ACTION>1:DEPLOY:#{action_status}</CONFIDENTIAL_NATIVE_ACTION><CONFIDENTIAL_NATIVE_ACTION_PLACEMENT>#{GENERATION}</CONFIDENTIAL_NATIVE_ACTION_PLACEMENT>"
    profile = ordinary ? '' : "<MEMORY_ENCRYPTION><TYPE>SEV</TYPE></MEMORY_ENCRYPTION><LS_NATIVE_LAUNCH_ATTEMPT>#{ATTEMPT}</LS_NATIVE_LAUNCH_ATTEMPT>"
    vm = "<VM><ID>1</ID><STATE>3</STATE><LCM_STATE>3</LCM_STATE>#{claim}<TEMPLATE><OS><UUID>#{UUID}</UUID></OS>#{profile}</TEMPLATE><HISTORY_RECORDS><HISTORY><SEQ>0</SEQ><HID>7</HID><STIME>100</STIME><HOSTNAME>fixture</HOSTNAME></HISTORY></HISTORY_RECORDS></VM>"
    xml = REXML::Document.new("<VMM_DRIVER_ACTION_DATA>#{reconcile ? '<LS_RECONCILE_LAUNCH>YES</LS_RECONCILE_LAUNCH>' : ''}#{vm}</VMM_DRIVER_ACTION_DATA>").root
    action = VmmAction.allocate
    action.instance_variable_set(:@main_action, :deploy)
    action.instance_variable_set(:@id, 1)
    if ticket
        action.instance_variable_set(:@one_drs_request, {
            action: :DEPLOY, id: '1', header: "ONE_DRS_REQUEST=#{'a' * 64}"
        }.freeze)
    end
    action.instance_variable_set(:@vmm, driver)
    action.instance_variable_set(:@vnm_src, network)
    action.instance_variable_set(:@xml_data, xml)
    action.instance_variable_set(:@data, {host: 'fixture', protected_launch_attempt: ordinary ? nil : ATTEMPT})
    ssh = Object.new
    def ssh.close; end
    action.instance_variable_set(:@ssh_src, ssh)
    rollback = [{driver: :vmm, action: :cancel}, {driver: :vnm, action: :clean}]
    steps = reconcile ? [] : [
        {driver: :vmm, action: :deploy, parameters: ['/fixture/deployment.1', :host], stdin: '<domain/>', fail_actions: rollback},
        {driver: :vnm, action: :post, parameters: [:deploy_info, :host], fail_actions: rollback}
    ]
    unless ordinary || omit_final
        steps << {driver: :vmm, action: :launch_receipt,
                  parameters: ['/fixture/deployment.1', reconcile ? 'READ' : 'COMMIT', :protected_launch_attempt, reconcile ? '' : :deploy_info],
                  stdin: vm, no_extra_params: true}
    end
    original_xml = xml.to_s
    action.run(steps)
    check(xml.to_s == original_xml, 'driver changed original native XML custody')
    [driver, network, vm]
end

Dir.mktmpdir('native-launch-driver-') do |root|
    path = File.join(root, 'vmm', 'kvm')
    FileUtils.mkdir_p(path)
    native = File.expand_path('../../vmm_mad/remotes', __dir__)
    %w[ccv1_lifecycle deploy shutdown cancel launch_receipt].each { |name| FileUtils.cp(File.join(native, 'kvm', name), path) }
    FileUtils.cp(File.join(native, 'lib', 'kvm', 'memory_encryption_guard.sh'), path)
    FileUtils.cp(File.expand_path('../../mad/sh/scripts_common.sh', __dir__), root)

    driver, network, vm = exercise(path, RECEIPT)
    check(driver.reply == ['DEPLOY', 'SUCCESS', 1, RECEIPT])
    check(network.parameters == "'#{UUID}' 'fixture'")
    check(driver.calls.map { |call| call[:action] } == [:deploy, :launch_receipt])
    check(driver.calls[0][:args] == ['/fixture/deployment.1', 'fixture', '1', 'fixture',
                                     "ONE_DRS_REQUEST=#{'a' * 64}", 'DEPLOY'])
    check(driver.calls[0][:no_extra])
    final = driver.calls.last
    check(final[:args] == ['/fixture/deployment.1', 'COMMIT', ATTEMPT, UUID])
    check(final[:stdin] == vm && final[:no_extra] && final[:host] == 'fixture')

    [UUID, "#{UUID} CCV1_LAUNCH", "#{UUID} LS_NATIVE_LAUNCH_VERIFIED #{ATTEMPT}",
     RECEIPT + ' extra', RECEIPT.sub(GENERATION, 'CCV2:0:8:100:1:DEPLOY'),
     RECEIPT.sub(ATTEMPT, UUID), RECEIPT.sub(UUID, '99999999-2222-3333-4444-555555555555')].each do |bad|
        driver, network = exercise(path, bad)
        check(driver.reply[1] == 'FAILURE' && network.calls.empty?)
        check(driver.calls.map { |call| call[:action] } == [:deploy])
    end
    driver, network = exercise(path, RECEIPT, network_status: 'FAILURE')
    check(driver.reply == ['DEPLOY', 'FAILURE', 1, "#{GENERATION} CCV2_OUTCOME_UNKNOWN"])
    check(driver.calls.map { |call| call[:action] } == [:deploy] && network.calls == [:post])
    driver, = exercise(path, RECEIPT, final_response: UUID)
    check(driver.reply[1] == 'FAILURE' && driver.calls.map { |call| call[:action] } == [:deploy, :launch_receipt])
    driver, = exercise(path, RECEIPT, omit_final: true)
    check(driver.reply[1] == 'FAILURE' && driver.calls.map { |call| call[:action] } == [:deploy])
    driver, network = exercise(path, UUID, ordinary: true)
    check(driver.reply == ['DEPLOY', 'SUCCESS', 1, UUID] && driver.checks.empty? && network.calls == [:post])

    driver, network, vm = exercise(path, RECEIPT, reconcile: true)
    check(driver.reply == ['DEPLOY', 'SUCCESS', 1, RECEIPT])
    check(driver.calls.map { |call| call[:action] } == [:launch_receipt] && network.calls.empty?)
    check(driver.calls[0][:args] == ['/fixture/deployment.1', 'READ', ATTEMPT, ''])
    check(driver.calls[0][:stdin] == vm && driver.calls[0][:no_extra])
    driver, network = exercise(path, RECEIPT, reconcile: true, reachable: false)
    check(driver.reply == ['DEPLOY', 'FAILURE', 1, "#{GENERATION} CCV2_OBSERVATION_UNAVAILABLE #{ATTEMPT} READ"])
    check(driver.calls.empty? && network.calls.empty?)
    [UUID, RECEIPT + ' extra', RECEIPT.sub(ATTEMPT, UUID)].each do |bad|
        driver, network = exercise(path, RECEIPT, final_response: bad, reconcile: true)
        check(driver.reply == ['DEPLOY', 'FAILURE', 1, "#{GENERATION} CCV2_OBSERVATION_UNAVAILABLE #{ATTEMPT} READ"])
        check(driver.calls.map { |call| call[:action] } == [:launch_receipt] && network.calls.empty?)
    end
    [false, true].each do |observe|
        driver, network = exercise(path, RECEIPT, reconcile: observe, ticket: false)
        check(driver.reply[1] == 'FAILURE' && driver.calls.empty? && network.calls.empty?)
    end
    driver, network = exercise(path, RECEIPT, reconcile: true, action_status: 'UNKNOWN')
    check(driver.reply[1] == 'FAILURE' && driver.calls.empty? && network.calls.empty?)
end

# Exercise the original ExecDriver READ routing, before any deployment file read.
class FixtureExec
    ACTION = VirtualMachineDriver::ACTION
    RESULT = DriverExecHelper::RESULT
    attr_reader :reply
    def initialize(xml); @hypervisor, @xml = 'kvm', REXML::Document.new(xml).root; end
    def decode(_message); @xml; end
    def action_is_local?(_action); false; end
    def send_message(*args); @reply = args; end
end
deploy_start = text.index("    def deploy(id, drv_message)\n")
deploy_end = text.index("\n    #\n    # SHUTDOWN action", deploy_start)
check(deploy_start && deploy_end)
FixtureExec.class_eval(text[deploy_start...deploy_end], source)
fixture_plan = Struct.new(:data, :steps) { def run(steps); self.steps = steps; end }
plan = fixture_plan.new({protected_launch_attempt: ATTEMPT, remote_dfile: '/fixture/deployment.1'}, nil)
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
puts 'NATIVE_DRIVER_JOINED_RECEIPT_REGRESSION_PASS'
