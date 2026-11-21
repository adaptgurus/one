#!/usr/bin/env ruby
# Source-only tests: all destination resolution and UDP transport are captured.
# Private RSA keys are ephemeral in memory; only test public PEM is written.
require 'json'
require 'tmpdir'
require 'fileutils'
require 'stringio'
require 'open3'
require 'digest'
require_relative '../../src/im_mad/remotes/lib/monitord_shell'

module CapturedMonitorTransport

    class << self
        attr_accessor :packets, :resolutions, :mode

        def reset
            self.packets = []
            self.resolutions = []
            self.mode = nil
        end
    end

    Address = Struct.new(:afamily, :ip_address)

    class Datagram

        def send(data, flags, address, port)
            raise IOError if CapturedMonitorTransport.mode == :failure

            CapturedMonitorTransport.packets << [data, flags, address, port]
            return data.bytesize - 1 if CapturedMonitorTransport.mode == :partial

            data.bytesize
        end

    end

end

class << Addrinfo

    def getaddrinfo(host, port, family, socktype)
        CapturedMonitorTransport.resolutions << [host, port, family, socktype]
        sleep 8 if CapturedMonitorTransport.mode == :timeout
        [CapturedMonitorTransport::Address.new(Socket::AF_INET, '192.0.2.10')]
    end

end

class << UDPSocket

    def open(_family)
        yield CapturedMonitorTransport::Datagram.new
    end

    def new(*)
        raise 'Uncaptured socket creation is forbidden in source tests'
    end

end

class << TCPSocket

    def new(*)
        raise 'TCP transport is forbidden in source tests'
    end

end

checks = []
check = lambda do |name, &block|
    raise "Failed: #{name}" unless block.call

    checks << name
end

private_key = OpenSSL::PKey::RSA.generate(2048)
public_key = private_key.public_key
der = OpenSSL::ASN1::Sequence.new([
    OpenSSL::ASN1::Integer.new(public_key.n),
    OpenSSL::ASN1::Integer.new(public_key.e)
]).to_der
pkcs1 = "-----BEGIN RSA PUBLIC KEY-----\n#{[der].pack('m')}-----END RSA PUBLIC KEY-----\n"
spki = public_key.public_to_pem
payload = ("  DISK=[ID=0,SIZE=4096]\nVM=[ID=3,USED_MB=5]\t" * 30) + "\n  end  \n"
config = lambda do |key, address = '192.0.2.10'|
    "# Private test configuration\nNETWORK = [\n" \
        " MONITOR_ADDRESS = \"#{address}\",\n PORT = 4124,\n PUBKEY = \"#{key}\",\n]\n" \
        "PROBES_PERIOD = [ BEACON_HOST=5, MONITOR_HOST=60 ]\n"
end
decode = lambda do |packet, encrypted|
    fields = packet.split(' ', 5)
    data = Zlib::Inflate.inflate(Base64.strict_decode64(fields.fetch(4)))
    if encrypted
        size = private_key.n.num_bytes
        raise 'Not whole encrypted RSA blocks' unless data.bytesize.positive? && data.bytesize % size == 0

        data = data.bytes.each_slice(size).map do |block|
            private_key.private_decrypt(block.pack('C*'))
        end.join
    end
    [fields, data]
end

Dir.mktmpdir('onedrs-monitor-shell-') do |tmp|
    cfg = File.join(tmp, 'monitord.conf')
    run = lambda do |text, data = payload, result = '0', oid = '-1', type = 'MONITOR_VM', mode = nil|
        File.binwrite(cfg, text)
        CapturedMonitorTransport.reset
        CapturedMonitorTransport.mode = mode
        err = StringIO.new
        rc = MonitorShellClient.run([cfg, type, result, oid], StringIO.new(data), err)
        [rc, err.string, CapturedMonitorTransport.packets.dup,
         CapturedMonitorTransport.resolutions.dup]
    end

    { 'SPKI inline' => spki, 'PKCS1 inline' => pkcs1,
      'SPKI flattened' => spki.tr("\n", ' '),
      'PKCS1 flattened' => pkcs1.tr("\n", ' '),
      'CRLF inline' => spki.gsub("\n", "\r\n") }.each do |label, pem|
        rc, err, packets, resolutions = run.call(config.call(pem))
        fields, decoded = decode.call(packets.fetch(0).fetch(0), true)
        check.call("#{label}: exact key, payload and one datagram") do
            rc.zero? && err.empty? && packets.size == 1 && resolutions.size == 1 &&
                fields[0, 4] == ['MONITOR_VM', 'SUCCESS', '-1', '0'] && decoded == payload.b
        end
    end

    { 'SPKI file' => spki, 'PKCS1 file' => pkcs1 }.each do |label, pem|
        key_file = File.join(tmp, "#{label}.pem")
        File.binwrite(key_file, pem)
        rc, err, packets, = run.call(config.call(key_file))
        check.call("#{label}: absolute path with spaces retains exact payload") do
            rc.zero? && err.empty? && packets.size == 1 &&
                decode.call(packets.first.first, true)[1] == payload.b
        end
    end

    unicode = ("é雪 \n" * 400).b + "\xff\x80\0".b
    rc, err, packets, = run.call(config.call(spki), unicode, 'SUCCESS', '17')
    fields, decoded = decode.call(packets.fetch(0).fetch(0), true)
    check.call('binary and multibyte block boundaries preserve every payload byte') do
        rc.zero? && err.empty? && decoded == unicode && fields[2] == '17' && fields[3].to_i.positive?
    end

    rc, err, packets, = run.call(config.call(''), payload, '7')
    fields, decoded = decode.call(packets.fetch(0).fetch(0), false)
    check.call('only explicit empty PUBKEY selects unchanged plaintext wire mode') do
        rc.zero? && err.empty? && fields[1] == 'FAILURE' && decoded == payload.b
    end

    ['auto', 'automatic.example'].each do |address|
        rc, _, _, resolutions = run.call(config.call(spki, address))
        check.call("exact auto handling for #{address}") do
            rc.zero? && resolutions.first.first == (address == 'auto' ? '127.0.0.1' : address)
        end
    end

    bad_configs = {
        'missing configured key file' => config.call(File.join(tmp, 'missing.pem')),
        'relative key file' => config.call('relative.pem'),
        'non-regular key' => config.call(tmp),
        'malformed configured inline PEM' => config.call('-----BEGIN PUBLIC KEY----- broken'),
        'multiple key frames' => config.call(spki + pkcs1),
        'whitespace is not explicit no-key mode' => config.call(' '),
        'missing PUBKEY' => config.call('').sub(' PUBKEY = "",', ''),
        'duplicate PUBKEY' => config.call(spki).sub(' PORT = 4124,', ' PORT = 4124, PUBKEY = "",'),
        'duplicate NETWORK' => config.call(spki) + config.call(''),
        'malformed quote' => config.call(spki).sub('PUBKEY = "', 'PUBKEY = '),
        'trailing text' => config.call(spki) + 'unexpected',
        'port outside range' => config.call(spki).sub('4124', '65536'),
        'missing address' => config.call(spki).sub(' MONITOR_ADDRESS = "192.0.2.10",', ''),
        'oversize config' => '#' + ('x' * MonitorShellClient::MAX_CONFIG)
    }
    bad_configs.each do |label, text|
        rc, err, packets, resolutions = run.call(text)
        check.call("refuses #{label} before transport without exposing input") do
            rc == 1 && packets.empty? && resolutions.empty? &&
                err == "send_to_monitor: packet preparation or delivery failed\n"
        end
    end

    CapturedMonitorTransport.reset
    refused_private_key = begin
        MonitorShellClient.new(MonitorShellClient::Config.new(config.call(private_key.to_pem)).network)
        false
    rescue ArgumentError
        true
    end
    check.call('refuses a private key in memory before transport without writing test private material') do
        refused_private_key && CapturedMonitorTransport.packets.empty? &&
            CapturedMonitorTransport.resolutions.empty?
    end

    commented = "# NETWORK = [ PUBKEY = \"\" ]\n" + config.call(spki)
    rc, _, packets, = run.call(commented)
    check.call('commented no-key configuration cannot override the real key') do
        rc.zero? && decode.call(packets.first.first, true)[1] == payload.b
    end

    drivers = "IM_MAD=[NAME=\"kvm\",THREADS=0]\nIM_MAD=[NAME=\"qemu\",THREADS=0]\n"
    rc, _, packets, = run.call(config.call(spki) + drivers)
    check.call('normal repeated top-level driver vectors retain one unambiguous encrypted NETWORK') do
        rc.zero? && decode.call(packets.first.first, true)[1] == payload.b
    end

    [MonitorShellClient::MAX_PAYLOAD + 1, 70_000].each do |bytes|
        rc, _, packets, resolutions = run.call(config.call(spki), 'a' * bytes)
        check.call("refuses #{bytes}-byte payload or resulting oversized ciphertext before transport") do
            rc == 1 && packets.empty? && resolutions.empty?
        end
    end

    ['-2', '2147483648', "1\n2"].each do |oid|
        rc, _, packets, resolutions = run.call(config.call(spki), payload, '0', oid)
        check.call("refuses invalid object identity #{oid.inspect} before transport") do
            rc == 1 && packets.empty? && resolutions.empty?
        end
    end

    [:failure, :partial, :timeout].each do |mode|
        started = Process.clock_gettime(Process::CLOCK_MONOTONIC)
        rc, err, packets, resolutions = run.call(config.call(spki), payload, '0', '-1', 'MONITOR_VM', mode)
        elapsed = Process.clock_gettime(Process::CLOCK_MONOTONIC) - started
        check.call("#{mode} delivery remains failure without fallback or retry") do
            rc == 1 && resolutions.size == 1 && packets.size <= 1 && elapsed < 7 &&
                err == "send_to_monitor: packet preparation or delivery failed\n"
        end
    end
end

puts JSON.pretty_generate(
    :status => 'PASS_MONITOR_SHELL_ENCRYPTION_SOURCE_ONLY',
    :ruby => RUBY_DESCRIPTION, :openssl => OpenSSL::OPENSSL_VERSION,
    :count => checks.size, :checks => checks,
    :test_key_custody => 'EPHEMERAL_PRIVATE_KEY_IN_MEMORY_ONLY',
    :socket_operations => 0, :daemon_starts => 0, :native_calls => 0,
    :production_keys_changed => false, :production_acceptance_credit => false
)
