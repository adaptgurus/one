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
require 'rexml/document'

# The legacy highest-mode label is informational, not a per-mode admission
# contract. Always emit explicit mode support and replace stale data on error.
module MemoryEncryptionProbe
    def self.unknown
        {
            'MEMORY_ENCRYPTION' => 'UNKNOWN',
            'MEMORY_ENCRYPTION_PROBE_STATUS' => 'UNKNOWN',
            'MEMORY_ENCRYPTION_SEV' => 'NO',
            'MEMORY_ENCRYPTION_SEV_ES' => 'NO',
            'MEMORY_ENCRYPTION_OBSERVED_AT' => '0'
        }
    end

    def self.positive_count?(element)
        value = element&.text.to_s.strip
        value.match?(/\A[0-9]+\z/) && value.to_i > 0
    end

    def self.parse(xml, observed_at)
        document = REXML::Document.new(xml)
        root = document.root
        return unknown unless root&.name == 'domainCapabilities' &&
                              root.elements.to_a('features').size == 1

        features = root.elements['features']
        return unknown unless %w[sev tdx launchSecurity].all? do |name|
            features.elements.to_a(name).size <= 1
        end

        sev = features.elements['sev']
        if sev
            return unknown unless %w[maxGuests maxESGuests sevsnp].all? do |name|
                sev.elements.to_a(name).size <= 1
            end
        end

        launch = features.elements['launchSecurity']
        return unknown if launch && launch.elements.to_a("enum[@name='sectype']").size > 1
        types = launch ? launch.elements.to_a("enum[@name='sectype']/value").map(&:text) : []
        # Older libvirt exposes the SEV feature without the launchSecurity enum.
        # If the enum is present it must explicitly admit the requested type.
        legacy_launch = !launch || (launch['supported'] == 'yes' && types.include?('sev'))
        legacy_sev = sev && sev['supported'] == 'yes' && legacy_launch &&
                     positive_count?(sev.elements['maxGuests'])
        legacy_es = sev && sev['supported'] == 'yes' && legacy_launch &&
                    positive_count?(sev.elements['maxESGuests'])

        snp = sev&.elements&.[]('sevsnp')
        snp_supported = (snp && snp['supported'] == 'yes') ||
                        (launch && launch['supported'] == 'yes' && types.include?('sev-snp'))
        tdx = features.elements['tdx']
        tdx_supported = (tdx && tdx['supported'] == 'yes') ||
                        (launch && launch['supported'] == 'yes' && types.include?('tdx'))

        label = if snp_supported
                    'SEV-SNP'
                elsif legacy_es
                    'SEV-ES'
                elsif legacy_sev
                    'SEV'
                elsif tdx_supported
                    'TDX'
                else
                    'NONE'
                end

        {
            'MEMORY_ENCRYPTION' => label,
            'MEMORY_ENCRYPTION_PROBE_STATUS' => 'OK',
            'MEMORY_ENCRYPTION_SEV' => legacy_sev ? 'YES' : 'NO',
            'MEMORY_ENCRYPTION_SEV_ES' => legacy_es ? 'YES' : 'NO',
            'MEMORY_ENCRYPTION_OBSERVED_AT' => observed_at.to_i.to_s
        }
    rescue StandardError
        unknown
    end
end

if $PROGRAM_NAME == __FILE__
    begin
        xml, _error, status = Open3.capture3('virsh', '-c', 'qemu:///system',
                                             'domcapabilities', '--virttype', 'kvm')
        attributes = status.success? ? MemoryEncryptionProbe.parse(xml, Time.now.to_i) :
                                       MemoryEncryptionProbe.unknown
    rescue StandardError
        attributes = MemoryEncryptionProbe.unknown
    end

    attributes.each {|key, value| puts "#{key}=#{value}" }
end
