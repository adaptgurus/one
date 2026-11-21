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

ONE_LOCATION = ENV['ONE_LOCATION']

if !ONE_LOCATION
    RUBY_LIB_LOCATION = '/usr/lib/one/ruby'
    GEMS_LOCATION     = '/usr/share/one/gems'
    ETC_LOCATION      = '/etc/one/'
else
    RUBY_LIB_LOCATION = ONE_LOCATION + '/lib/ruby'
    GEMS_LOCATION     = ONE_LOCATION + '/share/gems'
    ETC_LOCATION      = ONE_LOCATION + '/etc/'
end

# %%RUBYGEMS_SETUP_BEGIN%%
require 'load_opennebula_paths' unless defined?(ONE_DRS_QUALIFIED_DRIVER) && ONE_DRS_QUALIFIED_DRIVER == true
# %%RUBYGEMS_SETUP_END%%

$LOAD_PATH << RUBY_LIB_LOCATION

require 'DriverLogger'
require 'OpenNebulaDriver'
require 'getoptlong'

if defined?(ONE_DRS_QUALIFIED_DRIVER) && ONE_DRS_QUALIFIED_DRIVER == true
    # Retain LocalCommand's stdin/stdout, exit, timeout and logging behavior,
    # but pass the closed optimizer argv directly to Open3 without a shell.
    class QualifiedOneDRSCommand < LocalCommand
        private

        def execute
            capture3_timeout(*command, :pgroup => true, :stdin_data => @stdin,
                              :unsetenv_others => true)
        end
    end
end

# require 'shellwords'

# Scheduler Driver. This class executes place and optimize actions of the active
# scheduler
class SchedulerDriver < OpenNebulaDriver

    # Scheduler Driver Protocol constants
    ACTION = {
        :place    => 'PLACE',
        :optimize => 'OPTIMIZE'
    }

    # Init the driver
    def initialize(placer, optimizer, options = {})
        @options={
            :concurrency   => 15,
            :threaded      => false,
            :retries       => 0,
            :local_actions => {
                ACTION[:place]    => nil,
                ACTION[:optimize] => nil
            }
        }.merge!(options)

        super('scheduler', @options)

        @placer = placer
        @optimizer = optimizer

        placer_path = File.join(@local_scripts_path, @placer)

        raise "Scheduler place #{placer} not avialable" unless File.directory?(placer_path)

        optimizer_path = File.join(@local_scripts_path, @optimizer)

        raise "Scheduler optimize #{optimizer} not avialable" unless File.directory?(optimizer_path)

        register_action(ACTION[:place].to_sym, method('place'))

        register_action(ACTION[:optimize].to_sym, method('optimize'))
    end

    # Exectutes PLACE action using
    #   /var/lib/one/remotes/sched/one-drs/place <<STDIN
    #       <drv_message>
    #   STDIN
    def place(_id, drv_message)
        cmd = File.join(@local_scripts_path, @placer, 'place')
        rc  = LocalCommand.run(cmd, log_method(0, :encode => true), drv_message, nil)

        result, info = get_info_from_execution(rc, :encode => true)

        send_message(ACTION[:place], result, 0, Base64.strict_encode64(info))
    end

    # Exectutes OPTIMIZE action using
    #   /var/lib/one/remotes/sched/one-drs/optimize <cluster_id> <<STDIN
    #       <drv_message>
    #   STDIN
    def optimize(id, drv_message)
        if defined?(ONE_DRS_QUALIFIED_DRIVER) && ONE_DRS_QUALIFIED_DRIVER == true
            unless id.is_a?(String) && id.match?(/\A(?:0|[1-9][0-9]{0,9})\z/) && id.to_i <= 2_147_483_647
                send_message(ACTION[:optimize], RESULT[:failure], id,
                             Base64.strict_encode64('Qualified optimizer requires a canonical native cluster ID'))
                return
            end
            cmd = [{ 'PATH' => '/usr/bin:/bin', 'LANG' => 'C', 'LC_ALL' => 'C' },
                   '/usr/bin/python3.12', '-IBS',
                   '/var/lib/one/remotes/scheduler/one_drs/optimize', id]
            rc = QualifiedOneDRSCommand.run(cmd, log_method(id, :encode => true), drv_message, nil)
        else
            cmd = "#{File.join(@local_scripts_path, @optimizer, 'optimize')} #{id}"
            rc  = LocalCommand.run(cmd, log_method(id, :encode => true), drv_message, nil)
        end

        result, info = get_info_from_execution(rc, :encode => true)

        send_message(ACTION[:optimize], result, id, Base64.strict_encode64(info))
    end

end

################################################################################
# IPAM Driver Main program
################################################################################
opts = GetoptLong.new(
    ['--threads', '-t', GetoptLong::OPTIONAL_ARGUMENT],
    ['--placer', '-p', GetoptLong::REQUIRED_ARGUMENT],
    ['--optimizer', '-o', GetoptLong::REQUIRED_ARGUMENT]
)

placer    = 'rank'
optimizer = 'one_drs'
threads   = 1

begin
    opts.each do |opt, arg|
        case opt
        when '--placer'
            placer = arg
        when '--optimizer'
            optimizer = arg
        when '--threads'
            threads = arg.to_i
        end
    end

    SchedulerDriver.new(placer, optimizer, :concurrency => threads).start_driver
rescue StandardError => e
    STDERR.puts "Error starting driver: #{e.message}"
    exit(-1)
end
