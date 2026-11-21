#!/usr/bin/ruby
# Fixed native production profile. There is no environment/profile/path option.
abort 'Qualified scheduler does not accept arguments' unless ARGV.empty?

$LOAD_PATH.replace(['/usr/share/ruby', '/usr/lib64/ruby', '/usr/lib/one/ruby'])
abort 'Qualified scheduler cannot use RubyGems' if defined?(Gem)
abort 'Qualified scheduler cannot use an alternate installation' if ENV.key?('ONE_LOCATION')

ONE_DRS_QUALIFIED_DRIVER = true
Dir.chdir('/var/lib/one')
Process.setpriority(Process::PRIO_PROCESS, 0, 19)
ARGV.replace(['-t', '15', '-p', 'one_drs', '-o', 'one_drs'])
load '/usr/lib/one/mads/one_sched.rb'
