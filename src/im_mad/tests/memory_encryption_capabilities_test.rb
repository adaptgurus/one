# SPDX-License-Identifier: Apache-2.0
require 'minitest/autorun'
require_relative '../remotes/lib/memory_encryption_capabilities'

class MemoryEncryptionCapabilitiesTest < Minitest::Test
    def xml(max_guests, es_guests, modes = '<value>sev</value><value>sev-snp</value>')
        <<~XML
            <domainCapabilities>
              <domain>kvm</domain><machine>pc-q35-9.0</machine><arch>x86_64</arch>
              <os supported='yes'><enum name='firmware'><value>efi</value></enum></os>
              <cpu><mode name='host-passthrough' supported='yes'/></cpu>
              <features>
                <sev supported='yes'><maxGuests>#{max_guests}</maxGuests>
                  <maxESGuests>#{es_guests}</maxESGuests></sev>
                <launchSecurity supported='yes'><enum name='sectype'>#{modes}</enum></launchSecurity>
              </features>
            </domainCapabilities>
        XML
    end

    def test_exact_legacy_capabilities_are_independent_of_snp
        result = MemoryEncryptionCapabilities.parse(xml(20, 5), 123)
        assert_equal 'YES', result['MEMORY_ENCRYPTION_SEV']
        assert_equal 'YES', result['MEMORY_ENCRYPTION_SEV_ES']
        assert_equal 'YES', result['MEMORY_ENCRYPTION_SEV_SNP_DETECTED']
    end

    def test_zero_or_missing_contexts_do_not_authorize_profile
        result = MemoryEncryptionCapabilities.parse(xml(20, 0), 123)
        assert_equal 'YES', result['MEMORY_ENCRYPTION_SEV']
        assert_equal 'NO', result['MEMORY_ENCRYPTION_SEV_ES']
        result = MemoryEncryptionCapabilities.parse(xml('', ''), 123)
        assert_equal 'UNKNOWN', result['MEMORY_ENCRYPTION_SEV']
        assert_equal 'UNKNOWN', result['MEMORY_ENCRYPTION_SEV_ES']
    end

    def test_snp_detection_does_not_imply_legacy_launch
        result = MemoryEncryptionCapabilities.parse(xml(20, 5, '<value>sev-snp</value>'), 123)
        assert_equal 'UNKNOWN', result['MEMORY_ENCRYPTION_SEV']
        assert_equal 'UNKNOWN', result['MEMORY_ENCRYPTION_SEV_ES']
        assert_equal 'YES', result['MEMORY_ENCRYPTION_SEV_SNP_DETECTED']
    end

    def test_runtime_gate_requires_kernel_enablement_and_devices
        result = MemoryEncryptionCapabilities.parse(xml(20, 5), 123)
        MemoryEncryptionCapabilities.apply_runtime_gate(result, true, false, true)
        assert_equal 'V1', result['MEMORY_ENCRYPTION_RUNTIME_CHECK']
        assert_equal 'YES', result['MEMORY_ENCRYPTION_SEV']
        assert_equal 'NO', result['MEMORY_ENCRYPTION_SEV_ES']

        result = MemoryEncryptionCapabilities.parse(xml(20, 5), 123)
        MemoryEncryptionCapabilities.apply_runtime_gate(result, nil, true, true)
        assert_equal 'UNKNOWN', result['MEMORY_ENCRYPTION_SEV']
        assert_equal 'UNKNOWN', result['MEMORY_ENCRYPTION_SEV_ES']

        result = MemoryEncryptionCapabilities.parse(xml(20, 5), 123)
        MemoryEncryptionCapabilities.apply_runtime_gate(result, true, true, false)
        assert_equal 'UNKNOWN', result['MEMORY_ENCRYPTION_SEV']
        assert_equal 'UNKNOWN', result['MEMORY_ENCRYPTION_SEV_ES']
    end

    def test_inventory_counts_nonimportable_and_noncanonical_domains
        result = MemoryEncryptionCapabilities.unknown(123)
        MemoryEncryptionCapabilities.apply_active_inventory(result, "one-7\none-2\nforeign\none-7-other\none-01\n")
        assert_equal 'OK', result['MEMORY_ENCRYPTION_INVENTORY_STATUS']
        assert_equal 3, result['MEMORY_ENCRYPTION_ACTIVE_WILD_COUNT']
        assert_equal '2,7', result['MEMORY_ENCRYPTION_ACTIVE_MANAGED_IDS']
        MemoryEncryptionCapabilities.apply_active_inventory(result, "one-7\none-7\n")
        assert_equal 'UNKNOWN', result['MEMORY_ENCRYPTION_INVENTORY_STATUS']
        assert_equal(-1, result['MEMORY_ENCRYPTION_ACTIVE_WILD_COUNT'])
        MemoryEncryptionCapabilities.apply_active_inventory(result, "\n")
        assert_equal 'OK', result['MEMORY_ENCRYPTION_INVENTORY_STATUS']
        assert_equal 'NONE', result['MEMORY_ENCRYPTION_ACTIVE_MANAGED_IDS']
    end

    def test_ordinary_live_domain_requires_exact_identity_and_no_launch_security
        uuid = '12345678-1234-1234-1234-123456789abc'
        raw = "<domain type='kvm' id='2'><name>one-7</name><uuid>#{uuid}</uuid></domain>"
        assert MemoryEncryptionCapabilities.ordinary_live_domain(raw, 'one-7', uuid)
        refute MemoryEncryptionCapabilities.ordinary_live_domain(raw, 'one-8', uuid)
        refute MemoryEncryptionCapabilities.ordinary_live_domain(raw.sub(" id='2'", ''), 'one-7', uuid)
        refute MemoryEncryptionCapabilities.ordinary_live_domain(raw.sub('</domain>', "<launchSecurity type='sev'/></domain>"), 'one-7', uuid)
        refute MemoryEncryptionCapabilities.ordinary_live_domain(raw.sub('</domain>', "<uuid>#{uuid}</uuid></domain>"), 'one-7', uuid)
    end

    def test_bad_tuple_and_bad_xml_are_fail_closed
        result = MemoryEncryptionCapabilities.parse(xml(20, 5).sub('pc-q35-9.0','pc-i440fx'), 123)
        assert_equal 'UNKNOWN', result['MEMORY_ENCRYPTION_SEV']
        assert_equal 'UNKNOWN', result['MEMORY_ENCRYPTION_PROBE_STATUS']
        result = MemoryEncryptionCapabilities.parse('<broken>', 123)
        assert_equal 'UNKNOWN', result['MEMORY_ENCRYPTION_SEV']
    end
end
