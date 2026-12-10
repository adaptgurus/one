# SPDX-License-Identifier: Apache-2.0
require 'rexml/document'
require 'rexml/xpath'

# Parse the native KVM/q35 domcapabilities response. These are observed
# capabilities, not attestation, free context capacity or hardware qualification.
module MemoryEncryptionCapabilities
    def self.unknown(observed_at)
        {
            'MEMORY_ENCRYPTION' => 'NONE',
            'MEMORY_ENCRYPTION_PROBE_STATUS' => 'UNKNOWN',
            'MEMORY_ENCRYPTION_RUNTIME_CHECK' => 'UNKNOWN',
            'MEMORY_ENCRYPTION_SEV' => 'UNKNOWN',
            'MEMORY_ENCRYPTION_SEV_ES' => 'UNKNOWN',
            'MEMORY_ENCRYPTION_SEV_SNP_DETECTED' => 'UNKNOWN',
            'MEMORY_ENCRYPTION_TDX_DETECTED' => 'UNKNOWN',
            'MEMORY_ENCRYPTION_SEV_MAX_GUESTS' => -1,
            'MEMORY_ENCRYPTION_SEV_ES_MAX_GUESTS' => -1,
            'MEMORY_ENCRYPTION_INVENTORY_STATUS' => 'UNKNOWN',
            'MEMORY_ENCRYPTION_ACTIVE_WILD_COUNT' => -1,
            'MEMORY_ENCRYPTION_ACTIVE_MANAGED_IDS' => 'UNKNOWN',
            'MEMORY_ENCRYPTION_PROBED_AT' => observed_at,
            'MEMORY_ENCRYPTION_OBSERVED_AT' => observed_at.to_i.to_s
        }
    end

    # Separate read-only active-domain inventory from import-template discovery.
    # A domain without an importable template can still consume a context.
    def self.apply_active_inventory(result, output)
        result['MEMORY_ENCRYPTION_INVENTORY_STATUS'] = 'UNKNOWN'
        result['MEMORY_ENCRYPTION_ACTIVE_WILD_COUNT'] = -1
        result['MEMORY_ENCRYPTION_ACTIVE_MANAGED_IDS'] = 'UNKNOWN'
        return result unless output.bytesize <= 1_048_576

        names = output.lines(chomp: true)
        # virsh may append a blank display line, including for an empty host.
        names.pop while names.last == ''
        return result if names.length > 65_536
        return result unless names.all? { |name| name.bytesize <= 1024 && name.ascii_only? && name.match?(/\A[ -~]+\z/) }
        return result unless names.uniq.length == names.length

        ids = []
        wild = 0
        names.each do |name|
            match = /\Aone-(0|[1-9][0-9]{0,9})\z/.match(name)
            if match && match[1].to_i <= 2_147_483_647
                ids << match[1].to_i
            else
                wild += 1
            end
        end
        result['MEMORY_ENCRYPTION_ACTIVE_WILD_COUNT'] = wild
        result['MEMORY_ENCRYPTION_ACTIVE_MANAGED_IDS'] = ids.empty? ? 'NONE' : ids.sort.join(',')
        result['MEMORY_ENCRYPTION_INVENTORY_STATUS'] = 'OK'
        result
    end

    # An exact current ordinary-domain observation can reconcile only a
    # legacy ordinary reservation. It is never used to authorize VMI,
    # hardware attestation, boot completion or removal of encrypted context.
    def self.ordinary_live_domain(xml, expected_name, expected_uuid)
        return false if xml.empty? || xml.bytesize > 4_194_304 || xml.include?('<!DOCTYPE')
        return false unless expected_uuid.to_s.match?(/\A[0-9a-fA-F]{8}(?:-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12}\z/)
        doc = REXML::Document.new(xml)
        root = doc.root
        return false unless root && root.name == 'domain' && root.namespace.empty? && root['type'] == 'kvm'
        return false unless root['id'].to_s.match?(/\A[1-9][0-9]*\z/)
        %w[name uuid].each do |key|
            nodes = root.elements.to_a.select { |node| node.name.casecmp?(key) }
            return false unless nodes.length == 1 && nodes.first.name == key && nodes.first.namespace.empty? &&
                                nodes.first.attributes.empty? && nodes.first.elements.empty?
        end
        return false unless root.elements['name'].text == expected_name &&
                            root.elements['uuid'].text.to_s.casecmp?(expected_uuid)
        qemu = 'http://libvirt.org/schemas/domain/qemu/1.0'
        nodes = [root]
        root.each_recursive { |node| nodes << node if node.is_a?(REXML::Element) }
        return false if nodes.length > 100_000
        nodes.none? do |node|
            override = false
            node.attributes.each_attribute do |attr|
                override ||= attr.prefix == 'qemu' || attr.namespace == qemu
            end
            node.name.casecmp?('launchSecurity') || node.namespace == qemu ||
                node.prefix == 'qemu' || override
        end
    rescue StandardError
        false
    end

    def self.count(element)
        value = element&.text.to_s.strip
        return -1 unless value.match?(/\A[0-9]+\z/)

        parsed = Integer(value, 10)
        parsed <= 4_294_967_295 ? parsed : -1
    rescue ArgumentError
        -1
    end

    def self.support(count, tuple)
        return 'UNKNOWN' unless tuple && count >= 0

        count.positive? ? 'YES' : 'NO'
    end

    # domcapabilities can report hardware limits even if the kernel has not
    # enabled the corresponding mode. Never treat those limits as launch readiness.
    def self.apply_runtime_gate(result, sev, sev_es, devices_present)
        result['MEMORY_ENCRYPTION_RUNTIME_CHECK'] = 'V1'
        {'MEMORY_ENCRYPTION_SEV' => sev,
         'MEMORY_ENCRYPTION_SEV_ES' => sev_es}.each do |field, enabled|
            next unless result[field] == 'YES'

            enabled = false if field == 'MEMORY_ENCRYPTION_SEV_ES' && sev == false
            enabled = nil if field == 'MEMORY_ENCRYPTION_SEV_ES' && sev.nil?
            result[field] = if !devices_present || enabled.nil?
                                'UNKNOWN'
                            elsif enabled == false
                                'NO'
                            else
                                'YES'
                            end
        end
        result
    end

    def self.kernel_parameter(name)
        value = File.read("/sys/module/kvm_amd/parameters/#{name}").strip.downcase
        return true if %w[y yes 1].include?(value)
        return false if %w[n no 0].include?(value)

        nil
    rescue SystemCallError, IOError
        nil
    end

    def self.parse(xml, observed_at)
        result = unknown(observed_at)
        return result if xml.empty? || xml.bytesize > 4_194_304 || xml.include?('<!DOCTYPE')
        root = REXML::Document.new(xml).root
        return result unless root&.name == 'domainCapabilities' && root.namespace.empty? &&
                             root.elements.to_a('features').length == 1

        features = root.elements['features']
        return result unless %w[sev tdx launchSecurity].all? { |name| features.elements.to_a(name).length <= 1 }
        sev_fields = features.elements['sev']
        return result if sev_fields && !%w[maxGuests maxESGuests sevsnp].all? { |name| sev_fields.elements.to_a(name).length <= 1 }
        launch_fields = features.elements['launchSecurity']
        return result if launch_fields && launch_fields.elements.to_a("enum[@name='sectype']").length > 1

        machine = root.elements['machine']&.text.to_s
        firmware = REXML::XPath.match(root, "os/enum[@name='firmware']/value").map(&:text)
        cpu = REXML::XPath.first(root, "cpu/mode[@name='host-passthrough']")
        tuple = root.elements['domain']&.text == 'kvm' &&
                root.elements['arch']&.text == 'x86_64' &&
                (machine == 'q35' || machine.start_with?('pc-q35-')) &&
                firmware.include?('efi') && cpu && cpu['supported'] == 'yes'

        launch = features.elements['launchSecurity']
        types = REXML::XPath.match(features, "launchSecurity/enum[@name='sectype']/value").map(&:text)
        legacy_launch = launch.nil? || (launch['supported'] == 'yes' && types.include?('sev'))
        sev = features.elements['sev']
        sev_supported = sev && sev['supported'] == 'yes' && legacy_launch
        if sev_supported
            guests = count(sev.elements['maxGuests'])
            es_guests = count(sev.elements['maxESGuests'])
            result['MEMORY_ENCRYPTION_SEV_MAX_GUESTS'] = guests
            result['MEMORY_ENCRYPTION_SEV_ES_MAX_GUESTS'] = es_guests
            result['MEMORY_ENCRYPTION_SEV'] = support(guests, tuple)
            result['MEMORY_ENCRYPTION_SEV_ES'] = support(es_guests, tuple)
        elsif sev && sev['supported'] == 'no'
            result['MEMORY_ENCRYPTION_SEV'] = 'NO'
            result['MEMORY_ENCRYPTION_SEV_ES'] = 'NO'
        end

        # Detection of an advanced mode is separate from permission to launch it.
        if launch && launch['supported'] == 'yes'
            result['MEMORY_ENCRYPTION_SEV_SNP_DETECTED'] = types.include?('sev-snp') ? 'YES' : 'NO'
            result['MEMORY_ENCRYPTION_TDX_DETECTED'] = types.include?('tdx') ? 'YES' : 'NO'
        end
        snp = sev&.elements&.[]('sevsnp')
        result['MEMORY_ENCRYPTION_SEV_SNP_DETECTED'] = 'YES' if snp && snp['supported'] == 'yes'
        tdx = features.elements['tdx']
        result['MEMORY_ENCRYPTION_TDX_DETECTED'] = 'YES' if tdx && tdx['supported'] == 'yes'

        # Retain the historical display attribute; admission never uses it.
        result['MEMORY_ENCRYPTION'] =
            if result['MEMORY_ENCRYPTION_SEV_SNP_DETECTED'] == 'YES'
                'SEV-SNP'
            elsif result['MEMORY_ENCRYPTION_SEV_ES'] == 'YES'
                'SEV-ES'
            elsif result['MEMORY_ENCRYPTION_SEV'] == 'YES'
                'SEV'
            elsif result['MEMORY_ENCRYPTION_TDX_DETECTED'] == 'YES'
                'TDX'
            else
                'NONE'
            end
        result['MEMORY_ENCRYPTION_PROBE_STATUS'] = tuple ? 'OK' : 'UNKNOWN'
        result
    rescue REXML::ParseException
        unknown(observed_at)
    end
end
