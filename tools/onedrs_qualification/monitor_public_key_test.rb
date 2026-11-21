#!/usr/bin/env ruby
# Source-only checks. Keys exist only in this process; no socket, daemon,
# credential file, native API or probe is opened by these tests.
require 'json'
require_relative '../../src/im_mad/remotes/lib/monitord_client'

checks = []
check = lambda do |name, &block|
    raise "Failed: #{name}" unless block.call

    checks << name
end
refused = lambda do |value|
    begin
        MonitorClient.parse_public_key(value)
        false
    rescue ArgumentError => e
        e.message == 'Monitor public key must be one PKCS#1 or SPKI RSA public key'
    end
end
pem = lambda do |label, der|
    "-----BEGIN #{label}-----\n#{[der].pack('m')}-----END #{label}-----\n"
end

private_key = OpenSSL::PKey::RSA.generate(2048)
public_key = private_key.public_key
pkcs1_der = OpenSSL::ASN1::Sequence.new([
    OpenSSL::ASN1::Integer.new(public_key.n),
    OpenSSL::ASN1::Integer.new(public_key.e)
]).to_der
pkcs1 = pem.call('RSA PUBLIC KEY', pkcs1_der)
spki = public_key.public_to_pem

{ 'PKCS#1' => pkcs1, 'SPKI' => spki }.each do |label, encoded|
    { 'normal' => encoded, 'flattened' => encoded.tr("\n", ' '),
      'CRLF' => encoded.gsub("\n", "\r\n"),
      'surrounding whitespace' => " \t\n#{encoded}\r\n" }.each do |format, input|
        parsed = MonitorClient.parse_public_key(input)
        check.call("#{label} #{format} retains exact public RSA identity") do
            !parsed.private? && parsed.n == public_key.n && parsed.e == public_key.e &&
                parsed.public_to_der == public_key.public_to_der
        end
    end

    parsed = MonitorClient.parse_public_key(encoded)
    client = MonitorClient.allocate
    client.instance_variable_set(:@pubkey, parsed)
    payload = ('monitor-payload-with-block-boundary-' * 40) + "\nHOST_ID=0\n"
    packed = client.__send__(:pack, payload)
    ciphertext = Zlib::Inflate.inflate(Base64.strict_decode64(packed))
    block_size = private_key.n.num_bytes
    decrypted = ciphertext.bytes.each_slice(block_size).map do |block|
        private_key.private_decrypt(block.pack('C*'))
    end.join
    check.call("#{label} unchanged pack encrypts all blocks for the same private key") do
        ciphertext != payload && ciphertext.bytesize > block_size &&
            ciphertext.bytesize % block_size == 0 && decrypted == payload
    end
end

ec = OpenSSL::PKey::EC.generate('prime256v1')
bad = {
    'nil' => nil,
    'non-string' => 1,
    'empty' => '',
    'only whitespace' => " \r\n",
    'oversized' => ' ' * 16_385,
    'PKCS#1 private key' => private_key.to_pem,
    'PKCS#8 private key' => private_key.private_to_pem,
    'EC public key' => ec.public_to_pem,
    'unmatched closing label' => spki.sub('END PUBLIC KEY', 'END RSA PUBLIC KEY'),
    'multiple public keys' => spki + pkcs1,
    'leading text' => "unexpected\n" + spki,
    'trailing text' => spki + 'unexpected',
    'private DER under public armor' => pem.call('RSA PUBLIC KEY', private_key.to_der),
    'PKCS#1 DER under SPKI armor' => pem.call('PUBLIC KEY', pkcs1_der),
    'SPKI DER under PKCS#1 armor' => pem.call('RSA PUBLIC KEY', public_key.public_to_der),
    'invalid base64 character' => spki.sub("\n", "\n!"),
    'extra base64 padding' => spki.sub("-----END", "=\n-----END"),
    'trailing DER bytes' => pem.call('PUBLIC KEY', public_key.public_to_der + "\0"),
    'non-DER bytes' => pem.call('PUBLIC KEY', 'not an ASN.1 key'),
    'NUL suffix' => spki + "\0",
    'unsupported armor' => spki.gsub('PUBLIC KEY', 'CERTIFICATE')
}
bad.each { |label, input| check.call("refuses #{label} without leaking input") { refused.call(input) } }

puts JSON.pretty_generate(
    :status => 'PASS_MONITOR_RSA_PUBLIC_PEM_SOURCE_ONLY',
    :ruby => RUBY_DESCRIPTION,
    :openssl => OpenSSL::OPENSSL_VERSION,
    :count => checks.length,
    :checks => checks,
    :test_key_custody => 'EPHEMERAL_IN_MEMORY_ONLY',
    :socket_operations => 0,
    :daemon_starts => 0,
    :native_calls => 0,
    :production_keys_changed => false,
    :production_acceptance_credit => false
)
