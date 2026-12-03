require_relative '../../im_mad/remotes/kvm-probes.d/host/system/memory_encryption'

def assert(condition)
    raise 'memory encryption probe regression' unless condition
end

def probe(features)
    MemoryEncryptionProbe.parse("<domainCapabilities><features>#{features}</features></domainCapabilities>", 1000)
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
assert(p['MEMORY_ENCRYPTION_SEV'] == 'NO' && p['MEMORY_ENCRYPTION_SEV_ES'] == 'NO')
p = probe("<tdx supported='yes'/><sev supported='no'/>")
assert(p['MEMORY_ENCRYPTION'] == 'TDX')
p = probe(sev + "<launchSecurity supported='yes'><enum name='sectype'><value>sev-snp</value></enum></launchSecurity>")
assert(p['MEMORY_ENCRYPTION_SEV'] == 'NO')
p = probe("<sev supported='yes'><maxGuests>bad</maxGuests><maxESGuests>-1</maxESGuests></sev>")
assert(p['MEMORY_ENCRYPTION_SEV'] == 'NO' && p['MEMORY_ENCRYPTION_SEV_ES'] == 'NO')
assert(MemoryEncryptionProbe.parse('<invalid/>', 1000) == MemoryEncryptionProbe.unknown)
assert(MemoryEncryptionProbe.parse('<domainCapabilities>', 1000) == MemoryEncryptionProbe.unknown)
assert(probe(sev + sev) == MemoryEncryptionProbe.unknown)
assert(probe("<sev supported='yes'><maxGuests>12</maxGuests><maxGuests>0</maxGuests></sev>") == MemoryEncryptionProbe.unknown)
assert(probe(sev + "<launchSecurity supported='yes'><enum name='sectype'><value>sev</value></enum><enum name='sectype'><value>sev-snp</value></enum></launchSecurity>") == MemoryEncryptionProbe.unknown)
puts 'MEMORY_ENCRYPTION_PROBE_PASS'
