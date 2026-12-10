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
if $PROGRAM_NAME == __FILE__
    ONE_LOCATION = ENV['ONE_LOCATION'] unless defined?(ONE_LOCATION)

    if !ONE_LOCATION
        LIB_LOCATION      ||= '/usr/lib/one'
        RUBY_LIB_LOCATION ||= '/usr/lib/one/ruby'
        GEMS_LOCATION     ||= '/usr/share/one/gems'
    else
        LIB_LOCATION      ||= ONE_LOCATION + '/lib'
        RUBY_LIB_LOCATION ||= ONE_LOCATION + '/lib/ruby'
        GEMS_LOCATION     ||= ONE_LOCATION + '/share/gems'
    end

# %%RUBYGEMS_SETUP_BEGIN%%
require 'load_opennebula_paths'
# %%RUBYGEMS_SETUP_END%%

    $LOAD_PATH << RUBY_LIB_LOCATION
end

require 'open3'
require_relative '../../../lib/memory_encryption_capabilities'

if $PROGRAM_NAME == __FILE__
    # A failed probe must overwrite previous positive observations, never leave
    # an old capability authorized. The native monitor is intentionally read-only.
    observed_at = Time.now.to_i
    result = MemoryEncryptionCapabilities.unknown(observed_at)
    begin
        # Load the same trusted KVM remote configuration as the launch scripts.
        # A failed/missing configuration or nonlocal URI is not a hardware
        # capability for the V1 local /dev/kvm and /dev/sev observation.
        kvmrc = File.expand_path('../../../../etc/vmm/kvm/kvmrc', __dir__)
        uri, _stderr, config_status = Open3.capture3(
            'timeout', '--kill-after=2s', '10s', 'bash', '-c',
            'unset LIBVIRT_URI; . "$1" >/dev/null || exit 1; printf "%s" "$LIBVIRT_URI"',
            'memory-encryption-config', kvmrc
        )
        raise 'Unqualified confidential libvirt connection' unless config_status.success? && uri == 'qemu:///system'

        xml, _stderr, status = Open3.capture3(
            'timeout', '--kill-after=2s', '15s', 'virsh', '-c', uri,
            'domcapabilities', '--virttype', 'kvm', '--arch', 'x86_64', '--machine', 'q35'
        )
        if status.success?
            result = MemoryEncryptionCapabilities.parse(xml, observed_at)
            MemoryEncryptionCapabilities.apply_runtime_gate(
                result,
                MemoryEncryptionCapabilities.kernel_parameter('sev'),
                MemoryEncryptionCapabilities.kernel_parameter('sev_es'),
                File.chardev?('/dev/kvm') && File.chardev?('/dev/sev')
            )
            names, _stderr, list_status = Open3.capture3(
                'timeout', '--kill-after=2s', '15s', 'virsh', '-c', uri,
                '--readonly', 'list', '--name'
            )
            MemoryEncryptionCapabilities.apply_active_inventory(result, names) if list_status.success?
        end
    rescue StandardError
        result = MemoryEncryptionCapabilities.unknown(observed_at)
    end
    result.each do |key, value|
        if key == 'MEMORY_ENCRYPTION_ACTIVE_MANAGED_IDS'
            puts "#{key}=\"#{value}\""
        else
            puts "#{key}=#{value}"
        end
    end
end
