#!/usr/bin/env ruby

# -------------------------------------------------------------------------- #
# Copyright 2002-2026, OpenNebula Project, OpenNebula Systems                #
#                                                                            #
# Licensed under the Apache License, Version 2.0 (the "License"); you may    #
# not use this file except in compliance with the License. You may obtain    #
# a copy of the License at                                                   #
#                                                                            #
# http://www.apache.org/licenses/LICENSE-2.0                                 #
#                                                                            #
# Unless required by applicable law or agreed to in writing, software        #
# distributed under the License is distributed on an "AS IS" BASIS,          #
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.   #
# See the License for the specific language governing permissions and        #
# limitations under the License.                                             #
#--------------------------------------------------------------------------- #

# Set up the environment for the driver

ONE_LOCATION = ENV['ONE_LOCATION']

if !ONE_LOCATION
    RUBY_LIB_LOCATION = '/usr/lib/one/ruby'
    GEMS_LOCATION     = '/usr/share/one/gems'
    MAD_LOCATION      = '/usr/lib/one/mads'
    ETC_LOCATION      = '/etc/one/'
else
    RUBY_LIB_LOCATION = ONE_LOCATION + '/lib/ruby'
    GEMS_LOCATION     = ONE_LOCATION + '/share/gems'
    MAD_LOCATION      = ONE_LOCATION + '/lib/mads'
    ETC_LOCATION      = ONE_LOCATION + '/etc/'
end

# %%RUBYGEMS_SETUP_BEGIN%%
require 'load_opennebula_paths'
# %%RUBYGEMS_SETUP_END%%

$LOAD_PATH << RUBY_LIB_LOCATION
$LOAD_PATH << MAD_LOCATION

require 'VirtualMachineDriver'
require 'one_vnm'
require 'one_tm'
require 'one_datastore_exec'
require 'getoptlong'
require 'ssh_stream'
require 'rexml/document'
require 'shellwords'
require 'digest'

# VmmAction
class VmmAction

    attr_reader :data

    # Initialize a VmmAction object
    # @param[OpenNebula::ExecDriver] Driver to be used for the actions
    # @param[String] Id of the VM
    # @param[String] name of the actions as described in the VMM protocol
    # @param[xml_data] data sent from OpenNebula core
    def initialize(driver, id, action, xml_data)
        # Initialize object with xml data
        @vmm = driver
        @id  = id

        @main_action = action
        @xml_data    = @vmm.decode(xml_data)

        request = Thread.current[:one_drs_request]
        if request && request[:action] == action.to_s.upcase.to_sym &&
           request[:id] == id.to_s &&
           request[:header].match?(/\AONE_DRS_REQUEST=[0-9a-f]{64}\z/)
            @one_drs_request = request
        end

        @data = {}

        if @main_action == :deploy
            @data[:protected_launch_attempt] =
                @xml_data.elements['VM/TEMPLATE/LS_NATIVE_LAUNCH_ATTEMPT']&.text
        end

        # Check if SSH Forward Agent should be activated
        forward = @vmm.options[:delegate_actions].key?(action.to_s.upcase)

        get_data(:host)
        get_data(:deploy_id)
        get_data(:checkpoint_file)

        get_data(:local_dfile, :LOCAL_DEPLOYMENT_FILE)
        get_data(:remote_dfile, :REMOTE_DEPLOYMENT_FILE)

        # For migration
        get_data(:dest_host, :MIGR_HOST)

        # For disk hotplugging
        get_data(:disk_target_path)
        get_data(:tm_command)

        # VM template
        vm_template = @xml_data.elements['VM'].to_s
        @data[:vm]  = Base64.encode64(vm_template).delete("\n")

        # VM data for VNM
        src_drvs, src_xml = get_vnm_drivers(vm_template)

        # Initialize streams and vnm
        @ssh_src = @vmm.get_ssh_stream(action, @data[:host], @id)

        # Activate SSH Forward Agent
        @ssh_src.set_forward(forward)

        @vnm_src = VirtualNetworkDriver.new(
            src_drvs,
            :local_actions          => @vmm.options[:local_actions],
            :per_drvr_local_actions => VNMAD_LOCAL_ACTIONS,
            :message                => src_xml.to_s,
            :ssh_stream             => @ssh_src
        )

        if @data[:dest_host] && !@data[:dest_host].empty?
            dst_drvs, dst_xml = get_vnm_drivers(vm_template)

            @ssh_dst = @vmm.get_ssh_stream(action, @data[:dest_host], @id)

            # Activate SSH Forward Agent
            @ssh_dst.set_forward(forward)

            @vnm_dst = VirtualNetworkDriver.new(
                dst_drvs,
                :local_actions          => @vmm.options[:local_actions],
                :per_drvr_local_actions => VNMAD_LOCAL_ACTIONS,
                :message                => dst_xml.to_s,
                :ssh_stream             => @ssh_dst
            )
        end

        @tm = TransferManagerDriver.new(nil)

        @ds = DatastoreExecDriver.new
    end

    # Execute a set of steps defined with
    #  - :driver :vmm or :vnm to execute the step
    #  - :action for the step
    #  - :parameters command line paremeters for the action
    #  - :destination use next host
    #  - :fail_action steps to be executed if steps fail
    #  - :stdin for the action
    #  @param [Array] of steps
    #  @param [String] additional informartion to prepend to action information
    def run(steps, extra_info = nil)
        protected = protected_lifecycle?
        observation = @main_action == :deploy && @xml_data.elements['LS_RECONCILE_LAUNCH']&.text == 'YES'
        protected_backup = @main_action == :backup && protected_vm?
        pre_effect_rejected = (protected || protected_backup) &&
            (steps.empty? || !(protected_backup ? prepare_protected_backup : prepare_protected_lifecycle))
        if pre_effect_rejected
            result = DriverExecHelper::RESULT[:failure]
            @vmm.log(@id, 'Protected native action rejected before original effect steps')
            @data[:failed_info] = 'CCV2_NO_EFFECT'
            extra_info = nil
        else
            result = execute_steps(steps)
        end

        @ssh_src.close if @ssh_src
        @ssh_dst.close if @ssh_dst

        # Prepare the info for the OpenNebula core
        if !extra_info.nil?
            info = extra_info + ' '
        else
            info = ''
        end

        if !DriverExecHelper.failed?(result) && @main_action == :deploy &&
           @data[:protected_launch_attempt] && !@data[:protected_launch_receipt]
            result = DriverExecHelper::RESULT[:failure]
            @data[:failed_info] = 'NATIVE_LAUNCH_OUTCOME_UNKNOWN: durable final receipt missing.'
        end

        if DriverExecHelper.failed?(result)
            info << (@data[:failed_info] || '-')
        elsif @main_action == :deploy && @data[:protected_launch_attempt]
            # The final receipt is sent only after the original native
            # network post-boot step has also completed successfully.
            info << (@data[:protected_launch_receipt] || '-')
        elsif !@data["#{@main_action}_info".to_sym].nil?
            info << @data["#{@main_action}_info".to_sym]
        end

        # Preserve deploy_info as a UUID for the existing VNM post hook.
        # Correlate the final controller response only, after all steps finish.
        if protected
            generation = protected_generation
            if generation
                # The reserved NO_EFFECT marker is generated exclusively by
                # this controller-side preflight. A remote stderr/step error
                # is never authority to release a dispatched action claim.
                if DriverExecHelper.failed?(result)
                    info = if observation
                               "CCV2_OBSERVATION_UNAVAILABLE #{@data[:protected_launch_attempt]} READ"
                           else
                               pre_effect_rejected ? 'CCV2_NO_EFFECT' : 'CCV2_OUTCOME_UNKNOWN'
                           end
                elsif @main_action == :deploy
                    receipt = protected_launch_receipt(@data[:protected_launch_receipt].to_s)
                    unless receipt
                        result = DriverExecHelper::RESULT[:failure]
                        info = observation ? "CCV2_OBSERVATION_UNAVAILABLE #{@data[:protected_launch_attempt]} READ" : 'CCV2_OUTCOME_UNKNOWN'
                    else
                        # Preserve the original remote proof, with exactly one
                        # matching generation prefix in the final core reply.
                        info = receipt[1..].join(' ')
                    end
                elsif @main_action == :attach_nic
                    if @data[:attach_nic_info] == 'CCV1_NIC_ATTACHED'
                        info = 'CCV1_NIC_ATTACHED'
                    else
                        result = DriverExecHelper::RESULT[:failure]
                        info = 'CCV2_OUTCOME_UNKNOWN'
                    end
                elsif @data["#{@main_action}_info".to_sym] != 'CCV1_ABSENT'
                    result = DriverExecHelper::RESULT[:failure]
                    info = 'CCV2_OUTCOME_UNKNOWN'
                else
                    info = 'CCV1_ABSENT'
                end
                info = "#{generation} #{info}"
            else
                result = DriverExecHelper::RESULT[:failure]
                info = 'Protected native action placement unavailable'
            end
        end

        if protected_backup
            generation = protected_generation
            native = @data[:backup_info].to_s
            if generation && !DriverExecHelper.failed?(result) &&
               native.match?(/\A[0-9a-z]{1,64} [1-9][0-9]{0,18} (raw|qcow2)\z/)
                info = "#{generation} #{native}"
            else
                result = DriverExecHelper::RESULT[:failure]
                info = generation ? "#{generation} CCV2_OUTCOME_UNKNOWN" : 'Protected backup placement unavailable'
            end
        end

        @vmm.send_message(VirtualMachineDriver::ACTION[@main_action],
                          result, @id, info)
    end

    private

    PROTECTED_LIFECYCLE = [:deploy, :shutdown, :cancel, :attach_nic].freeze
    PROTECTED_EFFECTS = (PROTECTED_LIFECYCLE + [:launch_receipt]).freeze
    PROTECTED_REMOTE_FILES = %w[ccv1_lifecycle deploy shutdown cancel ../../scripts_common.sh launch_receipt memory_encryption_guard.sh].freeze
    PROTECTED_REMOTE_MARKER = '# LAYERSENTRY_CCV1_REMOTE_CONTRACT=2'.freeze

    def protected_lifecycle?
        PROTECTED_LIFECYCLE.include?(@main_action) && protected_vm?
    end

    def protected_vm?
        @xml_data.get_elements('VM/*').any? do |element|
            %w[CONFIDENTIAL_NATIVE_ACTION CONFIDENTIAL_NATIVE_ACTION_PLACEMENT].any? do |name|
                element.name.casecmp?(name)
            end
        end || @xml_data.get_elements('VM/TEMPLATE/*').any? do |element|
            element.name.casecmp?('MEMORY_ENCRYPTION')
        end
    end

    def protected_generation
        records = @xml_data.get_elements('VM/HISTORY_RECORDS')
        return nil unless records.length == 1
        history = records.first.get_elements('HISTORY').last
        return nil unless history

        values = %w[SEQ HID STIME].map do |key|
            nodes = history.get_elements(key)
            nodes.length == 1 ? nodes.first.text : nil
        end
        seq, hid, stime = values
        hosts = history.get_elements('HOSTNAME')
        return nil unless hosts.length == 1 && exact_protected_scalar?(hosts.first) &&
                          !hosts.first.text.to_s.empty? && hosts.first.text == @data[:host]
        return nil unless seq&.match?(/\A(?:0|[1-9][0-9]{0,9})\z/) &&
                          hid&.match?(/\A(?:0|[1-9][0-9]{0,9})\z/) &&
                          stime&.match?(/\A[1-9][0-9]{0,11}\z/)

        claims = @xml_data.get_elements('VM/*').select { |node| node.name.casecmp?('CONFIDENTIAL_NATIVE_ACTION') }
        return nil unless claims.length == 1 && claims.first.name == 'CONFIDENTIAL_NATIVE_ACTION' &&
                          exact_protected_scalar?(claims.first)
        match = claims.first.text.to_s.match(/\A([1-9][0-9]{0,15}):(DEPLOY|SHUTDOWN|CANCEL|BACKUP|ATTACH_NIC):PENDING\z/)
        return nil unless match && match[1].to_i <= 9_007_199_254_740_991 &&
                          match[2] == @main_action.to_s.upcase

        candidate = "CCV2:#{seq}:#{hid}:#{stime}:#{match[1]}:#{match[2]}"
        placement = @xml_data.get_elements('VM/*').select { |node| node.name.casecmp?('CONFIDENTIAL_NATIVE_ACTION_PLACEMENT') }
        return nil unless placement.length == 1 && placement.first.name == 'CONFIDENTIAL_NATIVE_ACTION_PLACEMENT' &&
                          exact_protected_scalar?(placement.first) &&
                          placement.first.text == candidate

        candidate
    end

    def protected_launch_receipt(info)
        fields = info.strip.split
        uuid = /\A[0-9a-fA-F]{8}(?:-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12}\z/
        return nil unless fields.length == 4 && fields[0] == protected_generation &&
                          uuid.match?(fields[1]) && @protected_uuid&.casecmp?(fields[1]) &&
                          fields[2] == 'LS_NATIVE_LAUNCH_VERIFIED' &&
                          fields[3] == @data[:protected_launch_attempt] && uuid.match?(fields[3])

        fields
    end

    def exact_protected_scalar?(element)
        element.namespace.empty? && element.attributes.empty? &&
            element.children.length == 1 && element.children.first.instance_of?(REXML::Text)
    end

    def protected_parameters(values)
        values.map { |value| Shellwords.escape(value.is_a?(Symbol) ? @data[value].to_s : value.to_s) }.join(' ')
    end

    def prepare_protected_backup
        return false unless protected_generation &&
            File.basename(@vmm.local_scripts_path) == 'kvm' &&
            @xml_data.get_elements('VM/ID').length == 1 &&
            @xml_data.elements['VM/ID'].text == @id.to_s &&
            @xml_data.elements['VM/STATE']&.text == '3' &&
            @xml_data.elements['VM/LCM_STATE']&.text == '70'
        templates = @xml_data.get_elements('VM/TEMPLATE')
        return false unless templates.length == 1
        template = templates.first
        types = template.get_elements('MEMORY_ENCRYPTION/TYPE')
        return false unless types.length == 1 && %w[SEV SEV-ES].include?(types.first.text)
        return false unless template.get_elements('TPM').empty? &&
            template.get_elements('RAW').empty? && template.get_elements('PCI').empty?
        uuid = template.elements['OS/UUID']&.text
        uuid && uuid == @xml_data.elements['VM/DEPLOY_ID']&.text &&
            uuid.match?(/\A[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}\z/)
    rescue StandardError
        false
    end

    def prepare_protected_lifecycle
        # Validated by the original worker against this action and VM at
        # construction. A backup or NIC claim does not mint a deploy ticket.
        return false if [:deploy, :shutdown, :cancel].include?(@main_action) &&
                        !@one_drs_request
        return false unless protected_generation &&
                            File.basename(@vmm.local_scripts_path) == 'kvm' &&
                            @id.to_s.match?(/\A(?:0|[1-9][0-9]{0,9})\z/) &&
                            @xml_data.get_elements('VM/ID').length == 1 &&
                            @xml_data.elements['VM/ID']&.text == @id.to_s

        # Do not route the protected effect through a local/custom alias.
        # The admitted capability and physical reservation belong to the
        # selected remote KVM host, not to the management frontend.
        return false if (PROTECTED_EFFECTS + [:ccv1_lifecycle]).any? { |action| @vmm.action_is_local?(action) }

        templates = @xml_data.get_elements('VM/TEMPLATE')
        return false unless templates.length == 1
        profiles = templates.first.get_elements('*').select { |element| element.name.casecmp?('MEMORY_ENCRYPTION') }
        return false unless profiles.length == 1 && profiles.first.name == 'MEMORY_ENCRYPTION' &&
                            profiles.first.namespace.empty? && profiles.first.attributes.empty? &&
                            profiles.first.get_elements('*').length == 1
        types = profiles.first.get_elements('TYPE')
        return false unless types.length == 1 && types.first.namespace.empty? &&
                            types.first.attributes.empty? && types.first.elements.empty? &&
                            %w[SEV SEV-ES].include?(types.first.text)
        records = @xml_data.get_elements('VM/TEMPLATE/OS/UUID')
        return false unless records.length == 1
        @protected_uuid = records.first.text.to_s
        return false unless @protected_uuid.match?(/\A[0-9a-fA-F]{8}(?:-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12}\z/)

        if @main_action == :deploy
            attempts = templates.first.get_elements('*').select { |element| element.name.casecmp?('LS_NATIVE_LAUNCH_ATTEMPT') }
            return false unless attempts.length == 1 && attempts.first.name == 'LS_NATIVE_LAUNCH_ATTEMPT' &&
                                exact_protected_scalar?(attempts.first) &&
                                attempts.first.text == @data[:protected_launch_attempt] &&
                                attempts.first.text.to_s.match?(/\A[0-9a-fA-F]{8}(?:-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12}\z/)
        end

        # Use the actual locally installed remotes candidate, rather than
        # accepting an old remote's success marker after it has executed.
        bundle_files = PROTECTED_REMOTE_FILES
        if @main_action == :attach_nic
            t = templates.first
            nics = t.get_elements('NIC')
            return false unless @xml_data.elements['VM/LCM_STATE']&.text == '25' &&
                @xml_data.elements['VM/DEPLOY_ID']&.text == @protected_uuid &&
                nics.length == 1 && %w[NIC_ALIAS PCI RAW CONTEXT NIC_DEFAULT].all? { |field| t.get_elements(field).empty? }
            nic = nics.first
            exact = lambda do |field, value|
                nodes = nic.get_elements(field)
                nodes.length == 1 && exact_protected_scalar?(nodes.first) && nodes.first.text == value
            end
            return false unless exact.call('NIC_ID','0') && exact.call('ATTACH','YES') &&
                exact.call('VN_MAD','layersentry_ovn') && exact.call('BRIDGE','br-int') &&
                exact.call('BRIDGE_TYPE','openvswitch') && exact.call('MODEL','virtio')
            @protected_nic_mac = nic.elements['MAC']&.text
            @protected_nic_target = nic.elements['TARGET']&.text
            return false unless @protected_nic_mac&.match?(/\A(?:[0-9a-f]{2}:){5}[0-9a-f]{2}\z/) &&
                @protected_nic_target&.match?(/\A[A-Za-z0-9][A-Za-z0-9_.-]{0,14}\z/) &&
                exact.call('MAC',@protected_nic_mac) && exact.call('TARGET',@protected_nic_target)
            bundle_files = PROTECTED_REMOTE_FILES + ['attach_nic']
        end
        bundle = bundle_files.map do |name|
            path = File.expand_path(name, @vmm.local_scripts_path)
            return false unless File.file?(path) && File.size(path).between?(1, 1_048_576)
            body = File.binread(path)
            return false unless body.lines.any? { |line| line.chomp == PROTECTED_REMOTE_MARKER }
            Digest::SHA256.hexdigest(body)
        end
        result, info = @vmm.do_action(
            protected_parameters(['check', @main_action.to_s] + bundle),
            @id, @data[:host], :ccv1_lifecycle,
            :respond => false, :ssh_stream => @ssh_src, :stdin => '',
            :no_extra_params => true, :is_local => false
        )
        return false unless result == DriverExecHelper::RESULT[:success] && info.strip == 'CCV1_REMOTE_READY'

        @protected_bundle = bundle
        true
    rescue StandardError
        false
    end

    def protected_effect(step, host, ssh, stdin)
        return [DriverExecHelper::RESULT[:failure], 'Protected native effect boundary changed'] unless
            @protected_bundle && !step[:destination] && !step[:is_local] &&
            host == @data[:host] && ssh == @ssh_src

        # The original rollback cancel is also a protected effect, even
        # when its parent action is DEPLOY. Use the original UUID/name.
        parameters = if [:deploy, :launch_receipt].include?(step[:action])
                         step[:parameters]
                     elsif step[:action] == :attach_nic
                         [@protected_uuid, "one-#{@id}", @protected_nic_mac, @protected_nic_target, 'CCV1']
                     else
                         [@protected_uuid, :host, 'CCV1', "one-#{@id}"]
                     end
        if [:deploy, :shutdown, :cancel].include?(step[:action])
            return [DriverExecHelper::RESULT[:failure], 'Missing original driver request'] unless @one_drs_request
            parameters += [@id.to_s, host, @one_drs_request[:header],
                           @one_drs_request[:action].to_s]
        end
        @vmm.do_action(
            protected_parameters(['execute', step[:action].to_s] + @protected_bundle + parameters),
            @id, host, :ccv1_lifecycle,
            :respond => false, :ssh_stream => ssh, :stdin => stdin,
            :no_extra_params => step[:action] != :attach_nic,
            :is_local => false
        )
    end

    # List of xpaths required by the VNM driver actions. TEMPLATE/NIC is
    # also required but added separately to the driver xml
    XPATH_LIST = [
        'ID', 'DEPLOY_ID', 'TEMPLATE/CONTEXT', 'USER_TEMPLATE', 'TEMPLATE/SECURITY_GROUP_RULE',
        'HISTORY_RECORDS/HISTORY/HOSTNAME', 'HISTORY_RECORDS/HISTORY/HID',
        'HISTORY_RECORDS/HISTORY/DS_ID', 'HISTORY_RECORDS/HISTORY/VM_MAD'
    ]

    DRIVER_NAMES = {
        :vmm => 'virtualization driver',
        :vnm => 'network driver',
        :tm  => 'transfer manager driver',
        :ds  => 'datastore driver'
    }

    # Prepares the list of drivers executed on the host and the xml that will
    # be sent to the network drivers. Builds VM template with required
    # attributes for the VirtualNetworkDriver.
    #  @param[String] The template of the VM.
    #  @return[Array] Returns a list of network drivers and the associated xml
    #  template.
    def get_vnm_drivers(vm_template)
        vm_template_xml = REXML::Document.new(vm_template).root
        vm_vnm_xml      = REXML::Document.new('<VM></VM>').root

        vnm_drivers = []

        XPATH_LIST.each do |xpath|
            vm_template_xml.elements.each(xpath) do |element|
                add_element_to_path(vm_vnm_xml, element, xpath)
            end
        end

        ['NIC', 'NIC_ALIAS', 'PCI'].each do |r|
            vm_template_xml.elements.each("TEMPLATE/#{r}") do |element|
                vn_mad = element.get_text('VN_MAD').to_s

                next if vn_mad.empty?

                vnm_drivers << vn_mad unless vnm_drivers.include?(vn_mad)

                add_element_to_path(vm_vnm_xml, element, "TEMPLATE/#{r}")
            end
        end

        [vnm_drivers, vm_vnm_xml]
    end

    # Executes a set of steps. If one step fails any recover action is performed
    # and the step execution breaks.
    # @param [Array] array of steps to be executed
    # @return [String, Hash] "SUCCESS/FAILURE" for the step set, and
    # information associated to each step (by :<action>_info). In case of
    # failure information is also in [:failed_info]
    def execute_steps(steps)
        result = DriverExecHelper.const_get(:RESULT)[:failure]

        steps.each do |step|
            # Execute Step
            case step[:driver]
            when :vmm
                if step[:destination]
                    host = @data[:dest_host]
                    ssh  = @ssh_dst
                else
                    host = @data[:host]
                    ssh  = @ssh_src
                end

                stdin = step[:stdin] || @xml_data.to_s
                no_extra_params = step[:no_extra_params] || false
                parameters = step[:parameters] || []

                # Preserve filename/deploy-id, host, VM id, host positions and
                # append the original worker context. Rollback CANCEL carries
                # the DEPLOY token that caused it, never a later VM snapshot.
                if @vmm.hypervisor == 'kvm' && @one_drs_request &&
                   [:deploy, :shutdown, :cancel].include?(step[:action]) &&
                   !no_extra_params
                    parameters += [@id, host, @one_drs_request[:header],
                                   @one_drs_request[:action].to_s]
                    no_extra_params = true
                end

                if protected_lifecycle? && PROTECTED_EFFECTS.include?(step[:action])
                    result, info = protected_effect(step, host, ssh, stdin)
                else
                    result, info = @vmm.do_action(
                        get_parameters(parameters),
                        @id,
                        host,
                        step[:action],
                        :script_name => step[:script_name],
                        :ssh_stream => ssh,
                        :respond => false,
                        :stdin => stdin,
                        :no_extra_params => no_extra_params,
                        :is_local => step[:is_local]
                    )
                end

            when :vnm
                if step[:destination]
                    vnm = @vnm_dst
                else
                    vnm = @vnm_src
                end

                params = get_parameters(step[:parameters])

                result, info = vnm.do_action(@id,
                                             step[:action],
                                             :parameters => params,
                                             :stdin => step[:stdin])
            when :tm
                result, info = @tm.do_transfer_action(
                    @id, step[:parameters], step[:stdin]
                )

            when :ds
                result, info = @ds.do_datastore_action(
                    @id, step[:parameters], step[:stdin]
                )

            else
                result = DriverExecHelper.const_get(:RESULT)[:failure]
                info   = "No driver in #{step[:action]}"
            end

            # Candidate remote scripts must establish their own evidence.
            # The Ruby execution wrapper cannot manufacture a success marker.
            if protected_lifecycle? && step[:driver] == :vmm &&
               PROTECTED_EFFECTS.include?(step[:action]) &&
               result == DriverExecHelper::RESULT[:success]
                case step[:action]
                when :deploy, :launch_receipt
                    receipt = protected_launch_receipt(info)
                    if !receipt || (@data[:protected_launch_domain] &&
                                    !@data[:protected_launch_domain].casecmp?(receipt[1]))
                        result = DriverExecHelper::RESULT[:failure]
                        info = 'Protected launch generation, attempt or UUID acknowledgement unavailable'
                    else
                        @data[:protected_launch_domain] = receipt[1]
                        @data[:protected_launch_receipt] = receipt.join(' ') if step[:action] == :launch_receipt
                        info = receipt[1] # VNM still receives only the original UUID.
                    end
                when :attach_nic
                    if info.strip.lines.last&.strip == 'CCV1_NIC_ATTACHED'
                        info = 'CCV1_NIC_ATTACHED'
                    else
                        result = DriverExecHelper::RESULT[:failure]
                        info = 'Protected NIC acknowledgement unavailable'
                    end
                when :shutdown, :cancel
                    if info.strip.lines.last&.strip == 'CCV1_ABSENT'
                        info = 'CCV1_ABSENT'
                    else
                        result = DriverExecHelper::RESULT[:failure]
                        info = 'Protected domain absence acknowledgement unavailable'
                    end
                end
            end

            # Save the step info
            @data["#{step[:action]}_info".to_sym] = info.strip

            # Roll back steps, store failed info and break steps
            if DriverExecHelper.failed?(result)
                # An uncertain protected launch is not proof that resources
                # can be destroyed or networking removed. Retain native custody.
                protected_effect = @main_action == :deploy && @data[:protected_launch_attempt] &&
                                   [:deploy, :post, :launch_receipt].include?(step[:action])
                execute_steps(step[:fail_actions]) if step[:fail_actions] && !protected_effect
                @data[:failed_info] = info

                @vmm.log(@id,
                         "Failed to execute #{DRIVER_NAMES[step[:driver]]} " \
                         "operation: #{step[:action]}.")

                # A failed protected native step cannot be masked by the
                # generic no_fail cleanup policy. Its outcome is unresolved.
                break if protected_lifecycle? && step[:driver] == :vmm &&
                         PROTECTED_EFFECTS.include?(step[:action])
                break unless step[:no_fail]

                result = DriverExecHelper::RESULT[:success]
            else
                @vmm.log(@id,
                         "Successfully execute #{DRIVER_NAMES[step[:driver]]}"\
                         " operation: #{step[:action]}.")
            end
        end

        result
    end

    # Prepare the parameters for the action step generating a blank separated
    # list of command arguments
    # @param [Hash] an action step
    def get_parameters(step_params)
        parameters = step_params || []

        parameters.map do |param|
            if param.is_a?(Symbol)
                "\'#{@data[param]}\'"
            else
                "\'#{param}\'"
            end
        end.join(' ')
    end

    # Extracts data from the XML argument of the VMM action
    # @param [Symbol] corresponding to a XML element
    # @param [String] an xpath for the XML element
    # @return [String] the element value
    def get_data(name, xml_path = nil)
        if xml_path
            path = xml_path.to_s
        else
            path = name.to_s.upcase
        end
        # rubocop:disable Style/GuardClause
        if (elem = @xml_data.elements[path])
            @data[name] = elem.text
        end
        # rubocop:enable Style/GuardClause
    end

    # Adds a REXML node to a specific xpath
    #
    # @param [REXML::Element] xml document to add to
    # @param [REXML::Element] element to add
    # @param [String] path where the element is inserted in the xml document
    # @return [REXML::Element]
    def add_element_to_path(xml, element, path)
        root = xml
        path.split('/')[0..-2].each do |path_element|
            xml = xml.add_element(path_element) if path_element
        end
        xml.add_element(element)
        root
    end

end

# The main class for the Sh driver
class ExecDriver < VirtualMachineDriver

    attr_reader :options, :hypervisor

    # Initializes the VMM driver
    # @param [String] hypervisor name identifies the plugin
    # @param [OpenNebulaDriver::options]
    def initialize(hypervisor, options = {})
        @options = {
            :threaded => true
        }.merge!(options)

        if options[:shell]
            @shell = options[:shell]
        else
            @shell = 'bash'
        end

        super("vmm/#{hypervisor}", @options)

        @hypervisor = hypervisor
    end

    # Creates an SshStream to execute commands on the target host
    # @param[String] the hostname of the host
    # @param[String] id of the VM to log messages
    # @return [SshStreamCommand]
    def get_ssh_stream(_aname, host, id)
        SshStreamCommand.new(host,
                             @remote_scripts_base_path,
                             log_method(id), nil, @shell)
    end

    #---------------------------------------------------------------------------
    #  Virtual Machine Manager Protocol Actions
    #---------------------------------------------------------------------------
    #
    # DEPLOY action, sends the deployment file to remote host
    #
    def deploy(id, drv_message)
        action = VmmAction.new(self, id, :deploy, drv_message)
        xml_data = decode(drv_message)
        reconcile = xml_data.elements['LS_RECONCILE_LAUNCH']
        attempt = action.data[:protected_launch_attempt]
        if attempt || reconcile
            uuid_pattern = /\A[0-9a-fA-F]{8}(?:-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12}\z/
            # Qualify only the original remote native KVM implementation,
            # not a configured replacement or local deployment script.
            if !attempt || !uuid_pattern.match?(attempt) ||
               @hypervisor != 'kvm' || action_is_local?(:deploy) || action_is_local?(:launch_receipt)
                send_message(ACTION[:deploy], RESULT[:failure], id,
                             'NATIVE_LAUNCH_OUTCOME_UNKNOWN: original protected driver unavailable.')
                return
            end
        end

        if reconcile
            if reconcile.text != 'YES' || !action.data[:remote_dfile]
                send_message(ACTION[:deploy], RESULT[:failure], id,
                             'NATIVE_LAUNCH_OUTCOME_UNKNOWN: invalid reconciliation request.')
                return
            end
            # No transfer, deployment-file rewrite, network pre/post, create,
            # resume, cancel or cleanup is replayed by reconciliation.
            action.run([{
                :driver => :vmm, :action => :launch_receipt,
                :parameters => [:remote_dfile, 'READ', :protected_launch_attempt, ''],
                :stdin => xml_data.elements['VM'].to_s, :no_extra_params => true
            }])
            return
        end

        # ----------------------------------------------------------------------
        #  Initialization of deployment data
        # ----------------------------------------------------------------------
        local_dfile = action.data[:local_dfile]

        if !local_dfile || !File.file?(local_dfile) || File.empty?(local_dfile)
            action.run([], 'Cannot open deployment file')
            return
        end

        domain = File.read(local_dfile)

        is_action_local = action_is_local?(:deploy)

        if is_action_local
            dfile = action.data[:local_dfile]
        else
            dfile = action.data[:remote_dfile]
        end

        # ----------------------------------------------------------------------
        #  Deployment Steps
        # ----------------------------------------------------------------------
        tm_command = xml_data.elements['TM_COMMAND']
        tm_command = tm_command.text if tm_command

        steps = []

        if tm_command && !tm_command.empty?
            steps << {
                :driver     => :tm,
                :action     => :tm_context,
                :parameters => tm_command.strip.split(' ')
            }
        end

        vm_dir=File.dirname(dfile)

        steps.concat([
                         # Execute pre-boot networking setup
                         {
                             :driver   => :vnm,
                             :action   => :pre
                         },

                         # Make vm_dir, store vm.xml and ds.xml
                         {
                             :driver          => :vmm,
                             :action          => '/bin/mkdir -p',
                             :is_local        => is_action_local,
                             :stdin           => '',
                             :no_extra_params => true,
                             :parameters      => [vm_dir]
                         },
                         {
                             :driver   => :vmm,
                             :action   => "/bin/cat - >#{vm_dir}/vm.xml",
                             :is_local => is_action_local,
                             :stdin    => xml_data.elements['VM'].to_s,
                             :no_extra_params => true
                         },
                         {
                             :driver   => :vmm,
                             :action   => "/bin/cat - >#{vm_dir}/ds.xml",
                             :is_local => is_action_local,
                             :stdin    => xml_data.elements['DATASTORE'].to_s,
                             :no_extra_params => true
                         },

                         # Boot the Virtual Machine
                         {
                             :driver       => :vmm,
                             :action       => :deploy,
                             :parameters   => [dfile, :host],
                             :stdin        => domain,
                             :fail_actions => [
                                 {
                                     :driver      => :vnm,
                                     :action      => :clean,
                                     :parameters  => [:host]
                                 }
                             ]
                         },

                         # Execute post-boot networking setup
                         {
                             :driver       => :vnm,
                             :action       => :post,
                             :parameters   => [:deploy_info, :host],
                             :fail_actions => [
                                 {
                                     :driver     => :vmm,
                                     :action     => :cancel,
                                     :parameters => [:deploy_info, :host]
                                 },
                                 {
                                     :driver     => :vnm,
                                     :action     => :clean,
                                     :parameters => [:host]
                                 }
                             ]
                         }
                     ])

        if attempt
            steps << {
                :driver => :vmm, :action => :launch_receipt,
                :parameters => [dfile, 'COMMIT', :protected_launch_attempt, :deploy_info],
                :stdin => xml_data.elements['VM'].to_s, :no_extra_params => true
            }
        end

        action.run(steps)
    end

    #
    # SHUTDOWN action, graceful shutdown and network clean up
    #
    def shutdown(id, drv_message)
        destroy(id, drv_message, :shutdown)
    end

    #
    # CANCEL action, destroys a VM and network clean up
    #
    def cancel(id, drv_message)
        destroy(id, drv_message, :cancel)
    end

    #
    # SAVE action, stops the VM and saves its state, network is cleaned up
    #
    def save(id, drv_message)
        action = VmmAction.new(self, id, :save, drv_message)

        steps = [
            # Save the Virtual Machine state
            {
                :driver     => :vmm,
                :action     => :save,
                :parameters => [:deploy_id, :checkpoint_file, :host]
            },
            # Execute networking clean up operations
            {
                :driver      => :vnm,
                :action      => :clean,
                :parameters  => [:host]
            }
        ]

        action.run(steps)
    end

    #
    # RESTORE action, restore a VM from a previous state, and restores network
    #
    def restore(id, drv_message)
        xml_data = decode(drv_message)

        tm_command = xml_data.elements['TM_COMMAND']
        tm_command = tm_command.text if tm_command

        steps = []

        if tm_command && !tm_command.empty?
            steps << {
                :driver     => :tm,
                :action     => :tm_context,
                :parameters => tm_command.strip.split(' ')
            }
        end

        action = VmmAction.new(self, id, :restore, drv_message)

        steps.concat([
                         # Execute pre-boot networking setup
                         {
                             :driver     => :vnm,
                             :action     => :pre
                         },
                         # Restore the Virtual Machine from checkpoint
                         {
                             :driver     => :vmm,
                             :action     => :restore,
                             :parameters => [:checkpoint_file, :host,
                                             :deploy_id]
                         },
                         # Execute post-boot networking setup
                         {
                             :driver       => :vnm,
                             :action       => :post,
                             :parameters   => [:deploy_id, :host],
                             :fail_actions => [
                                 {
                                     :driver     => :vmm,
                                     :action     => :cancel,
                                     :parameters => [:deploy_id, :host]
                                 }
                             ]
                         }
                     ])

        action.run(steps)
    end

    #
    # MIGRATE (live) action, migrates a VM to another host creating network
    #
    def migrate(id, drv_message)
        action = VmmAction.new(self, id, :migrate, drv_message)
        pre    = 'PRE'
        post   = 'POST'
        failed = 'FAIL'

        pre  << action.data[:tm_command]
        post << action.data[:tm_command]
        failed << action.data[:tm_command]

        same_host = action.data[:host] == action.data[:dest_host]

        steps = [
            # Execute a pre-migrate TM setup
            {
                :driver     => :tm,
                :action     => :tm_premigrate,
                :parameters => pre.split,
                :stdin      => action.data[:vm],
                :fail_actions => [
                    {
                        :driver     => :tm,
                        :action     => :tm_failmigrate,
                        :parameters => failed.split,
                        :stdin      => action.data[:vm],
                        :no_fail    => true
                    }
                ]
            }
        ]

        unless same_host
            # Execute pre-boot networking setup on migrating host
            steps << {
                :driver      => :vnm,
                :action      => :pre,
                :destination => true
            }
        end

        # Migrate the Virtual Machine
        steps << {
            :driver     => :vmm,
            :action     => :migrate,
            :parameters => [:deploy_id, :dest_host, :host],
            :fail_actions => [
                {
                    :driver     => :tm,
                    :action     => :tm_failmigrate,
                    :parameters => failed.split,
                    :stdin      => action.data[:vm],
                    :no_fail    => true
                }
            ]
        }

        unless same_host
            # Execute networking clean up operations
            # NOTE: VM is now in the new host. If we fail from now on, oned will
            # assume that the VM is in the previous host but it is in fact
            # migrated. Log errors will be shown in vm.log
            steps << {
                :driver       => :vnm,
                :action       => :clean,
                :parameters   => [:host],
                :no_fail      => true
            }

            # Execute post-boot networking setup on migrating host
            steps << {
                :driver       => :vnm,
                :action       => :post,
                :parameters   => [:deploy_id, :host],
                :destination  => true,
                :no_fail      => true
            }
        end

        steps << {
            :driver     => :tm,
            :action     => :tm_postmigrate,
            :parameters => post.split,
            :stdin      => action.data[:vm],
            :no_fail    => true
        }

        action.run(steps)
    end

    #
    # POLL action, gets information of a VM
    #
    def poll(id, drv_message)
        xml_data = decode(drv_message)

        data      = decode(drv_message)
        host      = data.elements['HOST'].text
        deploy_id = data.elements['DEPLOY_ID'].text

        do_action("#{deploy_id} #{host}", id, host, ACTION[:poll],
                  :stdin => xml_data.to_s)
    end

    # REBOOT action, reboots a running VM
    def reboot(id, drv_message)
        restart(id, drv_message, :reboot)
    end

    #
    # RESET action, resets a running VM
    #
    def reset(id, drv_message)
        restart(id, drv_message, :reset)
    end

    #
    # ATTACHDISK action, attaches a disk to a running VM
    #
    def attach_disk(id, drv_message)
        action   = ACTION[:attach_disk]
        xml_data = decode(drv_message)

        tm_command = ensure_xpath(xml_data, id, action, 'TM_COMMAND') || return
        tm_rollback = xml_data.elements['TM_COMMAND_ROLLBACK'].text.strip

        target_xpath = "VM/TEMPLATE/DISK[ATTACH='YES']/TARGET"
        target = ensure_xpath(xml_data, id, action, target_xpath) || return

        target_index = target.downcase[-1..-1].unpack('c').first - 97

        action = VmmAction.new(self, id, :attach_disk, drv_message)

        steps = [
            # Perform a PROLOG on the disk
            {
                :driver     => :tm,
                :action     => :tm_attach,
                :parameters => tm_command.split
            },
            # Run the attach vmm script
            {
                :driver       => :vmm,
                :action       => :attach_disk,
                :parameters   => [
                    :deploy_id,
                    :disk_target_path,
                    target,
                    target_index,
                    drv_message
                ],
                :fail_actions => [
                    {
                        :driver     => :tm,
                        :action     => :tm_detach,
                        :parameters => tm_rollback.split
                    }
                ]
            }
        ]

        action.run(steps)
    end

    #
    # DETACHDISK action, detach a disk from a running VM
    #
    def detach_disk(id, drv_message)
        action   = ACTION[:detach_disk]
        xml_data = decode(drv_message)

        tm_command = ensure_xpath(xml_data, id, action, 'TM_COMMAND') || return

        target_xpath = "VM/TEMPLATE/DISK[ATTACH='YES']/TARGET"
        target = ensure_xpath(xml_data, id, action, target_xpath) || return

        target_index = target.downcase[-1..-1].unpack('c').first - 97

        action = VmmAction.new(self, id, :detach_disk, drv_message)

        steps = [
            # Run the detach vmm script
            {
                :driver       => :vmm,
                :action       => :detach_disk,
                :parameters   => [
                    :deploy_id,
                    :disk_target_path,
                    target,
                    target_index
                ]
            },
            # Perform an EPILOG on the disk
            {
                :driver     => :tm,
                :action     => :tm_detach,
                :parameters => tm_command.split
            }
        ]

        action.run(steps)
    end

    #
    # SNAPSHOTCREATE action, creates a new system snapshot
    #
    def snapshot_create(id, drv_message)
        xml_data = decode(drv_message)

        host      = xml_data.elements['HOST'].text
        deploy_id = xml_data.elements['DEPLOY_ID'].text

        snap_id_xpath = "VM/TEMPLATE/SNAPSHOT[ACTIVE='YES']/SNAPSHOT_ID"
        snap_id       = xml_data.elements[snap_id_xpath].text.to_i

        do_action("#{deploy_id} #{snap_id}",
                  id,
                  host,
                  ACTION[:snapshot_create],
                  :script_name => 'snapshot_create',
                  :stdin => xml_data.to_s)
    end

    #
    # SNAPSHOTREVERT action, reverts to a system snapshot
    #
    def snapshot_revert(id, drv_message)
        xml_data = decode(drv_message)

        snap_id_xpath = "VM/TEMPLATE/SNAPSHOT[ACTIVE='YES']/HYPERVISOR_ID"
        snapshot_name = xml_data.elements[snap_id_xpath].text

        action = VmmAction.new(self, id, :snapshot_revert, drv_message)

        steps = [
            # Run the snapshot_revert action script
            {
                :driver       => :vmm,
                :action       => ACTION[:snapshot_revert],
                :script_name  => 'snapshot_revert',
                :parameters   => [:deploy_id, snapshot_name]
            },
            # Execute post-boot networking setup
            {
                :driver       => :vnm,
                :action       => :post,
                :skip         => ['elastic'],
                :parameters   => [:deploy_id, :host]
            }
        ]

        action.run(steps)
    end

    #
    # SNAPSHOTDELETE action, deletes a system snapshot
    #
    def snapshot_delete(id, drv_message)
        xml_data = decode(drv_message)

        host      = xml_data.elements['HOST'].text
        deploy_id = xml_data.elements['DEPLOY_ID'].text

        snap_id_xpath = "VM/TEMPLATE/SNAPSHOT[ACTIVE='YES']/HYPERVISOR_ID"
        snapshot_name = xml_data.elements[snap_id_xpath].text

        do_action("#{deploy_id} #{snapshot_name}",
                  id,
                  host,
                  ACTION[:snapshot_delete],
                  :script_name => 'snapshot_delete',
                  :stdin => xml_data.to_s)
    end

    #
    # RESIZEDISK action, resizes a disk on a running VM
    #
    def resize_disk(id, drv_message)
        action   = ACTION[:resize_disk]
        xml_data = decode(drv_message)

        tm_command = ensure_xpath(xml_data, id, action, 'TM_COMMAND') || return

        size_xpath = "VM/TEMPLATE/DISK[RESIZE='YES']/SIZE"
        size       = ensure_xpath(xml_data, id, action, size_xpath) || return

        disk_id_xpath = "VM/TEMPLATE/DISK[RESIZE='YES']/DISK_ID"
        disk_id       = ensure_xpath(xml_data, id,
                                     action, disk_id_xpath) || return

        action = VmmAction.new(self, id, :resize_disk, drv_message)

        steps = [
            # Perform the resize command
            {
                :driver     => :tm,
                :action     => :tm_resize,
                :parameters => tm_command.split
            },
            # Run the attach vmm script
            {
                :driver       => :vmm,
                :action       => :resize_disk,
                :parameters   => [
                    :deploy_id,
                    disk_id,
                    size,
                    drv_message,
                    :host
                ]
            }
        ]

        action.run(steps)
    end

    #
    # CLEANUP action, frees resources allocated in a host: VM and disk images
    #
    def cleanup(id, drv_message)
        xml_data = decode(drv_message)

        tm_command = xml_data.elements['TM_COMMAND'].text
        mhost      = xml_data.elements['MIGR_HOST'].text
        deploy_id  = xml_data.elements['DEPLOY_ID'].text

        action = VmmAction.new(self, id, :cleanup, drv_message)
        steps  = []

        # Cancel the VM at host (only if we have a valid deploy-id)
        if deploy_id && !deploy_id.empty?
            steps <<
                {
                    :driver     => :vmm,
                    :action     => :cancel,
                    :parameters => [:deploy_id, :host],
                    :no_fail    => true
                }
        end

        steps <<
            {
                :driver     => :vnm,
                :action     => :clean,
                :parameters => [:host],
                :no_fail    => true
            }

        # Cancel the VM at the previous host (in case of migration)
        if mhost && !mhost.empty?
            steps <<
                {
                    :driver      => :vmm,
                    :action      => :cancel,
                    :parameters  => [:deploy_id, :dest_host],
                    :destination => true,
                    :no_fail     => true
                }
            steps <<
                {
                    :driver  => :vnm,
                    :action  => :clean,
                    :parameters => [:host],
                    :destination => true,
                    :no_fail => true
                }
        end

        # Cleans VM disk images and directory
        if tm_command
            tm_command.each_line do |tc|
                tc.strip!

                next if tc.empty?

                steps <<
                    {
                        :driver     => :tm,
                        :action     => :tm_delete,
                        :parameters => tc.split,
                        :no_fail    => true
                    }
            end
        end

        action.run(steps)
    end

    #
    #  ATTACHNIC action to attach a new nic interface
    #
    def attach_nic(id, drv_message)
        action = ACTION[:attach_nic]
        xml_data = decode(drv_message)

        tm_command = xml_data.elements['TM_COMMAND']
        tm_command = tm_command.text if tm_command

        target_path = xml_data.elements['DISK_TARGET_PATH']
        target_path = target_path.text if target_path

        target_device = xml_data.elements['VM/TEMPLATE/CONTEXT/TARGET']
        target_device = target_device.text if target_device

        nic_alias = false

        if xml_data.elements["VM/TEMPLATE/NIC[ATTACH='YES']"]
            base_tmpl = "VM/TEMPLATE/NIC[ATTACH='YES']"
        elsif xml_data.elements["VM/TEMPLATE/PCI[ATTACH='YES']"]
            base_tmpl = "VM/TEMPLATE/PCI[ATTACH='YES']"
        else
            base_tmpl = "VM/TEMPLATE/NIC_ALIAS[ATTACH='YES']"
            nic_alias = true
        end

        begin
            source = xml_data.elements["#{base_tmpl}/BRIDGE"]
            mac    = xml_data.elements["#{base_tmpl}/MAC"]
            target = xml_data.elements["#{base_tmpl}/TARGET"]
            vn_mad = xml_data.elements["#{base_tmpl}/VN_MAD"]

            source = source.text.strip if source
            mac    = mac.text.strip if mac
            target = target.text.strip if target
            vn_mad = vn_mad.text.strip if vn_mad
        rescue StandardError
            send_message(action, RESULT[:failure], id,
                         'Missing VN_MAD, BRIDGE, TARGET or MAC in VM NIC')
            return
        end

        model = xml_data.elements["#{base_tmpl}/MODEL"]

        model = model.text unless model.nil?
        model = model.strip unless model.nil?
        model = '-' if model.nil?

        action = VmmAction.new(self, id, :attach_nic, drv_message)
        # Protected recovery hotplug admits only the original OVN pre,
        # attach and post path. No guest context operation, speculative
        # detach rollback or generic driver retries.
        if xml_data.get_elements('VM/CONFIDENTIAL_NATIVE_ACTION').any? ||
           xml_data.get_elements('VM/TEMPLATE/MEMORY_ENCRYPTION').any?
            steps = [
                {:driver => :vnm, :action => :pre},
                {:driver => :vmm, :action => :attach_nic},
                {:driver => :vnm, :action => :post, :parameters => [:deploy_id, :host]}
            ]
            action.run(steps)
            return
        end

        if !nic_alias
            steps = [
                # Execute pre-attach networking setup
                {
                    :driver   => :vnm,
                    :action   => :pre
                },
                # Attach the new NIC
                {
                    :driver     => :vmm,
                    :action     => :attach_nic,
                    :parameters => [:deploy_id, mac, source,
                                    model, vn_mad, target]
                },
                # Execute post-boot networking setup
                {
                    :driver       => :vnm,
                    :action       => :post,
                    :parameters   => [:deploy_id, :host],
                    :fail_actions => [
                        {
                            :driver     => :vmm,
                            :action     => :detach_nic,
                            :parameters => [:deploy_id, mac]
                        }
                    ]
                }
            ]
        elsif nic_alias
            steps = [
                # Execute pre-attach networking setup
                {
                    :driver   => :vnm,
                    :action   => :pre
                },
                # Execute post-boot networking setup
                {
                    :driver       => :vnm,
                    :action       => :post,
                    :parameters   => [:deploy_id, :host]
                }
            ]
        else
            steps = []
        end

        steps << {
            :driver     => :vmm,
            :action     => :prereconfigure,
            :parameters => [:deploy_id, target_device],
            :fail_actions => [
                {
                    :driver     => :vmm,
                    :action     => :detach_nic,
                    :parameters => [:deploy_id, mac]
                }
            ]
        }

        if tm_command && !tm_command.empty?
            steps << {
                :driver     => :tm,
                :action     => :tm_context,
                :parameters => tm_command.strip.split(' ')
            }
        end

        steps << {
            :driver     => :vmm,
            :action     => :reconfigure,
            :parameters => [:deploy_id, target_device, target_path]
        }

        action.run(steps)
    end

    #
    #  DETACHNIC action to detach a nic interface
    #
    def detach_nic(id, drv_message)
        action = ACTION[:detach_nic]
        xml_data = decode(drv_message)

        tm_command = xml_data.elements['TM_COMMAND']
        tm_command = tm_command.text if tm_command

        target_path = xml_data.elements['DISK_TARGET_PATH']
        target_path = target_path.text if target_path

        target_device = xml_data.elements['VM/TEMPLATE/CONTEXT/TARGET']
        target_device = target_device.text if target_device

        nic_alias = false

        if xml_data.elements["VM/TEMPLATE/NIC[ATTACH='YES']"]
            base_tmpl = "VM/TEMPLATE/NIC[ATTACH='YES']"
        elsif xml_data.elements["VM/TEMPLATE/PCI[ATTACH='YES']"]
            base_tmpl = "VM/TEMPLATE/PCI[ATTACH='YES']"
        else
            base_tmpl = "VM/TEMPLATE/NIC_ALIAS[ATTACH='YES']"
            nic_alias = true
        end

        begin
            mac = xml_data.elements["#{base_tmpl}/MAC"]
            mac = mac.text.strip
        rescue StandardError
            send_message(action, RESULT[:failure], id,
                         "Error in #{ACTION[:detach_nic]}, MAC needed in NIC")
            return
        end

        action = VmmAction.new(self, id, :detach_nic, drv_message)

        if !nic_alias
            steps = [
                # Detach the NIC
                {
                    :driver     => :vmm,
                    :action     => :detach_nic,
                    :parameters => [:deploy_id, mac]
                },
                # Clean networking setup
                {
                    :driver       => :vnm,
                    :action       => :clean,
                    :parameters   => [:host]
                }
            ]
        elsif nic_alias
            steps = [
                # Clean networking setup
                {
                    :driver       => :vnm,
                    :action       => :clean,
                    :parameters   => [:host]
                }
            ]
        else
            steps = []
        end

        steps << {
            :driver     => :vmm,
            :action     => :prereconfigure,
            :parameters => [:deploy_id, target_device]
        }

        if tm_command && !tm_command.empty?
            steps << {
                :driver     => :tm,
                :action     => :tm_context,
                :parameters => tm_command.strip.split(' ')
            }
        end

        steps << {
            :driver     => :vmm,
            :action     => :reconfigure,
            :parameters => [:deploy_id, target_device, target_path]
        }

        action.run(steps)
    end

    #
    # DISKSNAPSHOTCREATE action, takes a snapshot of a dis
    #
    def disk_snapshot_create(id, drv_message)
        xml_data = decode(drv_message)
        action   = ACTION[:disk_snapshot_create]

        # Check that live snapshot is supported
        vmm_driver_path = 'VM/HISTORY_RECORDS/HISTORY/VM_MAD'
        tm_driver_path  = "VM/TEMPLATE/DISK[DISK_SNAPSHOT_ACTIVE='YES']/TM_MAD"
        lvm_thin_enabled_path = "VM/TEMPLATE/DISK[DISK_SNAPSHOT_ACTIVE='YES']/LVM_THIN_ENABLE"

        vmm_driver = ensure_xpath(xml_data, id, action,
                                  vmm_driver_path) || return
        tm_driver  = ensure_xpath(xml_data, id, action,
                                  tm_driver_path) || return
        lvm_thin_enable = xml_data.elements[lvm_thin_enabled_path]&.text&.strip

        if tm_driver == 'fs_lvm_ssh' && lvm_thin_enable&.downcase == 'yes'
            tm_driver = 'lvm_thin'
        end

        if !LIVE_DISK_SNAPSHOTS.include?("#{vmm_driver}-#{tm_driver}")
            send_message(action, RESULT[:failure], id,
                         "Cannot perform a live #{action} operation")
            return
        end

        # Get TM command
        tm_command = ensure_xpath(xml_data, id, action, 'TM_COMMAND') || return

        tm_command_split = tm_command.split
        tm_command_split[0].sub!('.', '_LIVE.') \
            || (tm_command_split[0] += '_LIVE')

        action = VmmAction.new(self, id, :disk_snapshot_create, drv_message)

        steps = [
            {
                :driver     => :tm,
                :action     => :tm_snap_create_live,
                :parameters => tm_command_split
            }
        ]

        action.run(steps)
    end

    #
    #  UPDATECONF action to update context for running machine
    #
    def update_conf(id, drv_message)
        xml_data = decode(drv_message)

        tm_command = xml_data.elements['TM_COMMAND']
        tm_command = tm_command.text if tm_command

        target_path = xml_data.elements['DISK_TARGET_PATH']
        target_path = target_path.text if target_path

        target_device = xml_data.elements['VM/TEMPLATE/CONTEXT/TARGET']
        target_device = target_device.text if target_device

        action = VmmAction.new(self, id, :update_conf, drv_message)

        steps = []

        steps << {
            :driver     => :vmm,
            :action     => :prereconfigure,
            :parameters => [:deploy_id, target_device]
        }

        if tm_command && !tm_command.empty?
            steps << {
                :driver     => :tm,
                :action     => :tm_context,
                :parameters => tm_command.strip.split(' ')
            }
        end

        steps << {
            :driver     => :vmm,
            :action     => :reconfigure,
            :parameters => [:deploy_id, target_device, target_path]
        }

        action.run(steps)
    end

    #
    # UPDATESG action, deletes iptables rules and regenerate them
    #
    def update_sg(id, drv_message)
        xml_data = decode(drv_message)
        sg_id    = xml_data.elements['SECURITY_GROUP_ID'].text

        action = VmmAction.new(self, id, :update_sg, drv_message)

        steps = [
            # Execute update networking action
            {
                :driver       => :vnm,
                :action       => :update_sg,
                :parameters   => [:deploy_id]
            }
        ]

        action.run(steps, sg_id)
    end

    #
    # RESIZE action
    #
    def resize(id, drv_message)
        xml_data = decode(drv_message)

        host      = xml_data.elements['HOST'].text
        deploy_id = xml_data.elements['DEPLOY_ID'].text

        do_action(deploy_id.to_s,
                  id,
                  host,
                  ACTION[:resize],
                  :script_name => 'resize',
                  :stdin => xml_data.to_s)
    end

    def backup(id, drv_message)
        aname    = ACTION[:backup]
        xml_data = decode(drv_message)

        action   = VmmAction.new(self, id, :backup, drv_message)

        tm_command = ensure_xpath(xml_data, id, aname, 'TM_COMMAND') || return
        bck_mad    = ensure_xpath(xml_data, id, aname,
                                  'DATASTORE/DS_MAD') || return

        pre_tm  = tm_command.split
        post_tm = pre_tm.clone

        pre_tm[0]  = "PRE#{pre_tm[0]}"
        post_tm[0] = "POST#{post_tm[0]}"
        pre_name   = :prebackup
        post_name  = :postbackup

        state = xml_data.elements['/VMM_DRIVER_ACTION_DATA/VM/LCM_STATE'].text

        if state == '69'
            pre_tm[0]  = "#{pre_tm[0]}_LIVE"
            post_tm[0] = "#{post_tm[0]}_LIVE"

            pre_name   = :prebackup_live
            post_name  = :postbackup_live
        end

        ds_command = ['BACKUP', bck_mad].concat(pre_tm[2..-1])

        vm_xml = xml_data.elements['/VMM_DRIVER_ACTION_DATA/VM']

        failure_vm_xml = REXML::Document.new(vm_xml.to_s).root
        failure_vm_xml.add_element('BACKUP_RESULT').text = 'FAILURE'

        success_cleanup_steps = [
            # Cleanup backup and tmp files
            {
                :driver     => :tm,
                :action     => post_name,
                :parameters => post_tm,
                :stdin      => vm_xml
            }
        ]

        failure_cleanup_steps = [
            # Cleanup backup and tmp files
            {
                :driver     => :tm,
                :action     => post_name,
                :parameters => post_tm,
                :stdin      => failure_vm_xml
            }
        ]

        # Backup operation steps
        # TODO: failover steps
        steps = [
            # Generate backup files for VM disks
            {
                :driver       => :tm,
                :action       => pre_name,
                :parameters   => pre_tm,
                :stdin        => vm_xml,
                :fail_actions => failure_cleanup_steps
            },
            # Upload backup files to repo
            {
                :driver       => :ds,
                :action       => :backup,
                :parameters   => ds_command,
                :stdin        => <<~EOF,
                    <DS_DRIVER_ACTION_DATA>
                      #{xml_data.elements['DATASTORE']}
                      #{vm_xml}
                    </DS_DRIVER_ACTION_DATA>
                EOF
                :fail_actions => failure_cleanup_steps
            }
        ] + success_cleanup_steps

        action.run(steps)
    end

    def backup_cancel(id, drv_message)
        aname    = ACTION[:backup_cancel]
        xml_data = decode(drv_message)

        action = VmmAction.new(self, id, :backup_cancel, drv_message)

        tm_command = ensure_xpath(xml_data, id, aname, 'TM_COMMAND') || return
        bck_mad    = ensure_xpath(xml_data, id, aname, 'DATASTORE/DS_MAD') || return

        tm = tm_command.split

        ds_command = ['BACKUP_CANCEL', bck_mad].concat(tm[2..-1])
        vm_xml = xml_data.elements['/VMM_DRIVER_ACTION_DATA/VM']

        # Backup cancel operation steps
        steps = [
            {
                :driver     => :ds,
                :action     => :backup_cancel,
                :parameters => ds_command,
                :stdin      => vm_xml
            }
        ]

        action.run(steps)
    end

    #
    # UPDATENIC action, update network parameters
    #
    def update_nic(id, drv_message)
        xml_data = decode(drv_message)
        vn_id    = xml_data.elements['VIRTUAL_NETWORK_ID'].text

        action = VmmAction.new(self, id, :update_nic, drv_message)

        steps = [
            # Execute update networking action
            {
                :driver       => :vnm,
                :action       => :update_nic,
                :parameters   => [:deploy_id, vn_id],
                :stdin        => Base64.encode64(xml_data.elements['VM'].to_s)
            }
        ]

        action.run(steps, vn_id)
    end

    def exec(id, drv_message)
        xml_data = decode(drv_message)

        host = xml_data.elements['HOST'].text

        cmd = xml_data.elements['VM/TEMPLATE/QEMU_GA_EXEC/COMMAND'].text
        cmd_stdin = xml_data.elements['VM/TEMPLATE/QEMU_GA_EXEC/STDIN'].text
        params = [id, host, Shellwords.escape(cmd), cmd_stdin].join(' ')

        do_action(params,
                  id,
                  host,
                  ACTION[:exec],
                  :script_name => 'exec',
                  :stdin => xml_data.to_s,
                  :no_extra_params => true)
    end

    def exec_cancel(id, drv_message)
        xml_data = decode(drv_message)

        host = xml_data.elements['HOST'].text

        do_action('',
                  id,
                  host,
                  ACTION[:exec_cancel],
                  :script_name => 'exec_cancel',
                  :stdin => xml_data.to_s)
    end

    private

    def ensure_xpath(xml_data, id, action, xpath)
        value = xml_data.elements[xpath].text.strip
        raise if value.empty?

        value
    rescue StandardError
        send_message(action, RESULT[:failure], id,
                     "Cannot perform #{action}, expecting #{xpath}")
        nil
    end

    def restart(id, drv_message, signal)
        action = VmmAction.new(self, id, signal, drv_message)

        reboot_step = {
            :driver => :vmm,
                :action       => signal,
                :parameters   => [:deploy_id, :host]
        }

        steps = [reboot_step]

        action.run(steps)
    end

    def destroy(id, drv_message, signal)
        action = VmmAction.new(self, id, signal, drv_message)
        parameters = [:deploy_id, :host]
        record = decode(drv_message)
        if @hypervisor == 'kvm' && record.elements['VM/TEMPLATE/MEMORY_ENCRYPTION']
            uuid = record.elements['VM/TEMPLATE/OS/UUID']&.text
            if !uuid || !uuid.match?(/\A[0-9a-fA-F]{8}-(?:[0-9a-fA-F]{4}-){3}[0-9a-fA-F]{12}\z/) ||
               !id.to_s.match?(/\A(?:0|[1-9][0-9]*)\z/)
                action.run([], 'Protected shutdown identity unavailable')
                return
            end
            # Use native configured UUID even after a lost deploy acknowledgement.
            action.data[:deploy_id] = uuid
            parameters += ['CCV1', "one-#{id}"]
        end

        steps = [
            # Shutdown the Virtual Machine
            {
                :driver     => :vmm,
                :action     => signal,
                :parameters => parameters
            },
            # Execute networking clean up operations
            {
                :driver     => :vnm,
                :action     => :clean,
                :parameters => [:host]
            }
        ]

        action.run(steps)
    end

end

################################################################################
#
# Virtual Machine Manager Execution Driver - Main Program
#
################################################################################

ENV_CONF = Hash.new('').merge!(ENV)
LIVE_DISK_SNAPSHOTS = ENV_CONF['LIVE_DISK_SNAPSHOTS'].split
VNMAD_LOCAL_ACTIONS = ENV_CONF['VNMAD_LOCAL_ACTIONS'].split

opts = GetoptLong.new(
    ['--retries',           '-r', GetoptLong::OPTIONAL_ARGUMENT],
    ['--threads',           '-t', GetoptLong::OPTIONAL_ARGUMENT],
    ['--local',             '-l', GetoptLong::REQUIRED_ARGUMENT],
    ['--delegate',          '-d', GetoptLong::REQUIRED_ARGUMENT],
    ['--shell',             '-s', GetoptLong::REQUIRED_ARGUMENT],
    ['--parallel',          '-p', GetoptLong::NO_ARGUMENT],
    ['--timeout',           '-w', GetoptLong::OPTIONAL_ARGUMENT]
)

hypervisor         = ''
retries            = 0
threads            = 15
shell              = 'bash'
local_actions      = {}
delegate_actions   = OpenNebulaDriver.parse_actions_list('migrate')
single_host        = true
timeout            = nil

begin
    opts.each do |opt, arg|
        case opt
        when '--retries'
            retries = arg.to_i
        when '--threads'
            threads = arg.to_i
        when '--local'
            local_actions = OpenNebulaDriver.parse_actions_list(arg)
        when '--delegate'
            delegate_actions = OpenNebulaDriver.parse_actions_list(arg)
        when '--shell'
            shell = arg
        when '--parallel'
            single_host = false
        when '--timeout'
            timeout = arg.to_i
        end
    end
rescue StandardError
    exit(-1)
end

if ARGV.length >= 1
    hypervisor = ARGV.shift
else
    exit(-1)
end

exec_driver = ExecDriver.new(hypervisor,
                             :concurrency        => threads,
                             :retries            => retries,
                             :local_actions      => local_actions,
                             :delegate_actions   => delegate_actions,
                             :shell              => shell,
                             :single_host        => single_host,
                             :timeout            => timeout)

exec_driver.start_driver
