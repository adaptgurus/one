require_relative '../../im_mad/remotes/lib/memory_encryption_capabilities'

def assert(condition)
    raise 'memory encryption probe regression' unless condition
end

def probe(features)
    MemoryEncryptionCapabilities.parse("<domainCapabilities><domain>kvm</domain><arch>x86_64</arch><machine>q35</machine><os><enum name='firmware'><value>efi</value></enum></os><cpu><mode name='host-passthrough' supported='yes'/></cpu><features>#{features}</features></domainCapabilities>", 1000)
end

sev = "<sev supported='yes'><maxGuests>12</maxGuests><maxESGuests>0</maxESGuests></sev>"
p = probe(sev)
assert(p['MEMORY_ENCRYPTION'] == 'SEV')
assert(p['MEMORY_ENCRYPTION_SEV'] == 'YES')
assert(p['MEMORY_ENCRYPTION_SEV_ES'] == 'NO')
assert(p['MEMORY_ENCRYPTION_OBSERVED_AT'] == '1000')
p = probe("<sev supported='yes'><maxGuests>12</maxGuests><maxESGuests>6</maxESGuests></sev>")
assert(p['MEMORY_ENCRYPTION_SEV'] == 'YES' && p['MEMORY_ENCRYPTION_SEV_ES'] == 'YES')
p = probe("<sev supported='yes'><maxGuests>0</maxGuests><maxESGuests>0</maxESGuests><sevsnp supported='yes'/></sev>")
assert(p['MEMORY_ENCRYPTION'] == 'SEV-SNP')
assert(p['MEMORY_ENCRYPTION_SEV'] != 'YES' && p['MEMORY_ENCRYPTION_SEV_ES'] != 'YES')
p = probe("<tdx supported='yes'/><sev supported='no'/>")
assert(p['MEMORY_ENCRYPTION'] == 'TDX')
p = probe(sev + "<launchSecurity supported='yes'><enum name='sectype'><value>sev-snp</value></enum></launchSecurity>")
assert(p['MEMORY_ENCRYPTION_SEV'] != 'YES')
p = probe("<sev supported='yes'><maxGuests>bad</maxGuests><maxESGuests>-1</maxESGuests></sev>")
assert(p['MEMORY_ENCRYPTION_SEV'] != 'YES' && p['MEMORY_ENCRYPTION_SEV_ES'] != 'YES')
assert(MemoryEncryptionCapabilities.parse('<invalid/>', 1000) == MemoryEncryptionCapabilities.unknown(1000))
assert(MemoryEncryptionCapabilities.parse('<domainCapabilities>', 1000) == MemoryEncryptionCapabilities.unknown(1000))
assert(probe(sev + sev) == MemoryEncryptionCapabilities.unknown(1000))
assert(probe("<sev supported='yes'><maxGuests>12</maxGuests><maxGuests>0</maxGuests></sev>") == MemoryEncryptionCapabilities.unknown(1000))
assert(probe(sev + "<launchSecurity supported='yes'><enum name='sectype'><value>sev</value></enum><enum name='sectype'><value>sev-snp</value></enum></launchSecurity>") == MemoryEncryptionCapabilities.unknown(1000))
puts 'MEMORY_ENCRYPTION_PROBE_PASS'
