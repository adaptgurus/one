#!/usr/bin/env ruby
# Runs the real shell function with only its three configuration roots remapped
# into an owned temporary directory. UDP and legacy nc are captured, never sent.
require 'json'
require 'tmpdir'
require 'fileutils'
require 'open3'
require 'base64'
require 'zlib'
require 'openssl'
require 'digest'

root = File.expand_path('../..', __dir__)
shell_path = File.join(root, 'src/mad/sh/scripts_common.sh')
shell = File.read(shell_path)
function = shell[/^function send_to_monitor \{\n.*?^\}\n/m]
raise 'Missing production entry point' unless function

legacy = ARGV == ['--legacy']
raise 'Unexpected test mode' unless ARGV.empty? || legacy

private_key = OpenSSL::PKey::RSA.generate(2048)
public_pem = private_key.public_key.public_to_pem
payload = "  VM=[ID=3,DISK=[ID=0,SIZE=4096]]\n\t  keep spaces \n" * 20
checks = []
check = lambda do |name, &block|
    raise "Failed: #{name}" unless block.call

    checks << name
end
packet_payload = lambda do |text|
    Zlib::Inflate.inflate(Base64.strict_decode64(text.strip.split(' ', 5).fetch(4)))
end
decrypt = lambda do |text|
    encrypted = packet_payload.call(text)
    size = private_key.n.num_bytes
    raise 'Packet did not contain complete RSA ciphertext blocks' unless encrypted.bytesize.positive? && encrypted.bytesize % size == 0

    encrypted.bytes.each_slice(size).map { |part| private_key.private_decrypt(part.pack('C*')) }.join
end

Dir.mktmpdir('onedrs-monitor-entry-') do |tmp|
    system_config = File.join(tmp, 'system/etc/one/monitord.conf')
    remote_config = File.join(tmp, 'agent/one_db/etc/monitord.conf')
    location = File.join(tmp, 'one-location')
    capture = File.join(tmp, 'capture.json')
    nc_capture = File.join(tmp, 'legacy-packet.txt')
    stub = File.join(tmp, 'capture_transport.rb')
    File.write(stub, <<~RUBY)
        require 'socket'
        require 'json'
        require 'base64'
        class << Addrinfo
          def getaddrinfo(host, port, family, kind)
            raise 'Unexpected transport arguments' unless kind == :DGRAM && port == 4124
            [Struct.new(:afamily, :ip_address).new(Socket::AF_INET, host)]
          end
        end
        class << UDPSocket
          def open(_family)
            socket = Object.new
            def socket.send(data, flags, address, port)
              File.open(ENV.fetch('MONITOR_TEST_CAPTURE'), File::WRONLY | File::CREAT | File::EXCL, 0600) do |file|
                file.write(JSON.generate({packet: Base64.strict_encode64(data), flags: flags, address: address, port: port}))
              end
              data.bytesize
            end
            yield socket
          end
          def new(*)
            raise 'Uncaptured socket creation'
          end
        end
    RUBY
    [File.dirname(remote_config), File.dirname(system_config), File.join(location, 'etc')].each { |p| FileUtils.mkdir_p(p) }
    installed = function.gsub('/var/tmp/one_db/etc/monitord.conf', remote_config)
                        .gsub('/etc/one/monitord.conf', system_config)
    config = lambda do |pem, address|
        "NETWORK = [\n MONITOR_ADDRESS = \"#{address}\",\n PORT = 4124,\n PUBKEY = \"#{pem}\",\n]\n"
    end
    entry = File.join(tmp, 'remotes/scripts_common.sh')
    FileUtils.mkdir_p(File.dirname(entry))
    File.write(entry, installed)
    env = {'ONE_LOCATION' => location, 'ONE_LOCAL_VAR' => File.join(location, 'var'),
           'MONITOR_TEST_CAPTURE' => capture, 'MONITOR_TEST_NC_CAPTURE' => nc_capture,
           'RUBYOPT' => "-r#{stub}"}
    invoke = lambda do |path|
        FileUtils.rm_f([capture, nc_capture])
        command = <<~BASH
            nc() { cat > "$MONITOR_TEST_NC_CAPTURE"; }
            export -f nc
            source "$1"
            send_to_monitor MONITOR_VM 0 -1 "$2"
        BASH
        Open3.capture3(env, 'bash', '-c', command, '--', path, payload)
    end

    if legacy
        File.write(remote_config, config.call(public_pem, '192.0.2.10'))
        _, _, status = invoke.call(entry)
        raw = File.binread(nc_capture)
        inflated = packet_payload.call(raw)
        check.call('old inline SPKI configuration sends plaintext instead of RSA ciphertext') do
            status.success? && !File.exist?(capture) && inflated.start_with?('VM=[ID=3,DISK=') &&
                inflated != payload.b && inflated.include?('keep spaces')
        end
    else
        lib_source = File.join(root, 'src/im_mad/remotes/lib')
        files = ['monitord_shell.rb', 'monitord_client.rb']
        remote_lib = File.join(tmp, 'remotes/im/lib')
        FileUtils.mkdir_p(remote_lib)
        files.each { |name| FileUtils.cp(File.join(lib_source, name), File.join(remote_lib, name)) }

        # A real missing configuration returns without a helper or transport.
        out, err, status = invoke.call(entry)
        check.call('no configuration keeps the ordinary no-send success behavior') do
            status.success? && out.empty? && err.empty? && !File.exist?(capture) && !File.exist?(nc_capture)
        end

        File.write(remote_config, config.call(public_pem, '192.0.2.10'))
        File.write(system_config, config.call('', '192.0.2.11'))
        File.write(File.join(location, 'etc/monitord.conf'), config.call('', '192.0.2.12'))
        out, err, status = invoke.call(entry)
        captured = JSON.parse(File.read(capture))
        check.call('remote installed helper and agent config precedence encrypt exact payload') do
            status.success? && out.empty? && err.empty? && !File.exist?(nc_capture) &&
                captured['address'] == '192.0.2.10' && decrypt.call(Base64.strict_decode64(captured['packet'])) == payload.b
        end

        FileUtils.rm(remote_config)
        File.write(system_config, config.call(public_pem, '192.0.2.11'))
        frontend_entry = File.join(location, 'lib/sh/scripts_common.sh')
        FileUtils.mkdir_p(File.dirname(frontend_entry))
        File.write(frontend_entry, installed)
        frontend_lib = File.join(location, 'var/remotes/im/lib')
        FileUtils.mkdir_p(frontend_lib)
        files.each { |name| FileUtils.cp(File.join(lib_source, name), File.join(frontend_lib, name)) }
        out, err, status = invoke.call(frontend_entry)
        captured = JSON.parse(File.read(capture))
        check.call('frontend installed helper uses ONE_LOCATION library and system config precedence') do
            status.success? && out.empty? && err.empty? && captured['address'] == '192.0.2.11' &&
                decrypt.call(Base64.strict_decode64(captured['packet'])) == payload.b
        end

        FileUtils.rm(system_config)
        File.write(File.join(location, 'etc/monitord.conf'), config.call(public_pem, '192.0.2.12'))
        out, err, status = invoke.call(frontend_entry)
        captured = JSON.parse(File.read(capture))
        check.call('ONE_LOCATION config remains the final supported config source') do
            status.success? && out.empty? && err.empty? && captured['address'] == '192.0.2.12' &&
                decrypt.call(Base64.strict_decode64(captured['packet'])) == payload.b
        end

        File.write(File.join(location, 'etc/monitord.conf'), config.call('/missing-configured-public-key', '192.0.2.12'))
        out, err, status = invoke.call(frontend_entry)
        check.call('shell propagates bad-key failure without plaintext or nc fallback') do
            !status.success? && out.empty? && !File.exist?(capture) && !File.exist?(nc_capture) &&
                err == "send_to_monitor: packet preparation or delivery failed\n"
        end

        FileUtils.rm(File.join(frontend_lib, 'monitord_shell.rb'))
        out, err, status = invoke.call(frontend_entry)
        check.call('missing installed helper fails closed before any transport') do
            !status.success? && out.empty? && !File.exist?(capture) && !File.exist?(nc_capture) &&
                err == "send_to_monitor: installed monitor helper is unavailable\n"
        end
    end
end

puts JSON.pretty_generate(
    :status => legacy ? 'REPRODUCED_LEGACY_INLINE_KEY_PLAINTEXT_FAILURE' : 'PASS_MONITOR_SHELL_ENTRYPOINT_SOURCE_ONLY',
    :ruby => RUBY_DESCRIPTION, :count => checks.size, :checks => checks,
    :shell_source_sha256 => Digest::SHA256.hexdigest(shell),
    :config_roots_remapped_for_source_test => true,
    :test_key_custody => 'EPHEMERAL_PRIVATE_KEY_IN_MEMORY_ONLY',
    :socket_operations => 0, :daemon_starts => 0, :native_calls => 0,
    :production_keys_changed => false, :production_acceptance_credit => false
)
