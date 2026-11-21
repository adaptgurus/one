#!/usr/bin/env ruby

# Copyright 2002-2026, OpenNebula Project, OpenNebula Systems
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy at http://www.apache.org/licenses/LICENSE-2.0
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

require 'strscan'
require 'timeout'
require_relative 'monitord_client'

# The shell monitor uses the same RSA/chunk/compression wire format as the
# ordinary monitor client. No transport is opened until the entire packet has
# been validated and packed. A configured but unusable key never selects the
# explicitly unencrypted configuration.
class MonitorShellClient < MonitorClient

    MAX_CONFIG = 65_536
    MAX_PAYLOAD = 1_048_576
    MAX_DATAGRAM = 65_507
    TIMEOUT_SECONDS = 5

    # Parse the scalar/vector configuration grammar without evaluating shell or
    # Ruby expressions. Quoted multiline PEM values must remain one value.
    class Config

        def initialize(text)
            raise ArgumentError unless text.bytesize <= MAX_CONFIG

            @scanner = StringScanner.new(text)
        end

        def network
            fields = assignments(false)
            value = fields.fetch('NETWORK')
            raise ArgumentError unless value.is_a?(Hash)

            value
        end

        private

        def space
            loop do
                @scanner.skip(/[ \t\r\n]+/)
                break unless @scanner.skip(/#[^\r\n]*/)
            end
        end

        def assignments(vector)
            fields = {}
            loop do
                space
                if vector && @scanner.scan(/\]/)
                    return fields
                end
                return fields if !vector && @scanner.eos?

                name = @scanner.scan(/[A-Za-z_][A-Za-z_0-9]*/)&.upcase
                # Native configuration may repeat unrelated top-level driver
                # vectors (for example IM_MAD). NETWORK must remain unique,
                # and every individual vector must have unambiguous fields.
                duplicate = fields.key?(name) && (vector || name == 'NETWORK')
                raise ArgumentError unless name && !duplicate && fields.size < 256

                space
                raise ArgumentError unless @scanner.scan(/=/)

                space
                if @scanner.scan(/\[/)
                    raise ArgumentError if vector

                    fields[name] = assignments(true)
                else
                    fields[name] = scalar
                end
                space
                if vector
                    next if @scanner.scan(/,/)
                    next if @scanner.peek(1) == ']'

                    raise ArgumentError
                end
                @scanner.scan(/,/)
            end
        end

        def scalar
            unless @scanner.scan(/"/)
                value = @scanner.scan(/[^\s,\[\]#"=]+/)
                raise ArgumentError unless value

                return value
            end

            value = +''
            loop do
                char = @scanner.getch
                raise ArgumentError unless char
                return value if char == '"'

                if char == '\\'
                    char = @scanner.getch
                    raise ArgumentError unless ['"', '\\'].include?(char)
                end
                value << char
            end
        end

    end

    def self.read_regular(path, limit)
        File.open(path, File::RDONLY | File::NONBLOCK) do |file|
            raise ArgumentError unless file.stat.file?

            data = file.read(limit + 1)
            raise ArgumentError unless data && data.bytesize <= limit

            data
        end
    end

    def initialize(network)
        address = network.fetch('MONITOR_ADDRESS')
        port = network.fetch('PORT')
        configured_key = network.fetch('PUBKEY')
        unless address.is_a?(String) && /\A[A-Za-z0-9_.:%-]{1,253}\z/.match?(address) &&
               port.is_a?(String) && /\A[1-9][0-9]{0,4}\z/.match?(port) &&
               port.to_i <= 65_535 && configured_key.is_a?(String)
            raise ArgumentError
        end

        @host = address == 'auto' ? '127.0.0.1' : address
        @port = port.to_i
        @pubkey = nil

        return if configured_key.empty?

        pem = if configured_key.lstrip.start_with?('-----BEGIN ')
                  configured_key
              else
                  # Native monitord documents an absolute path for the frontend
                  # key. Agent-generated configuration contains the PEM itself.
                  raise ArgumentError unless configured_key.start_with?('/') &&
                                             !configured_key.include?("\0")

                  self.class.read_regular(configured_key, 16_384)
              end
        @pubkey = MonitorClient.parse_public_key(pem)
    end

    def packet(type, result, object_id, payload)
        unless (MESSAGE_TYPES + ['LOG']).include?(type) &&
               /\A(?:-1|0|[1-9][0-9]{0,9})\z/.match?(object_id) &&
               object_id.to_i <= 2_147_483_647 && payload.bytesize <= MAX_PAYLOAD
            raise ArgumentError
        end

        status = ['0', 'SUCCESS'].include?(result) ? 'SUCCESS' : 'FAILURE'
        timestamp = object_id == '-1' ? 0 : Time.now.to_i
        # Binary encoding makes pack's unchanged block slicing operate on bytes,
        # preserving whitespace, newlines and multibyte payloads exactly.
        data = "#{type} #{status} #{object_id} #{timestamp} #{pack(payload.b)}"
        raise ArgumentError if data.bytesize > MAX_DATAGRAM

        data
    end

    def transmit(data)
        address = Addrinfo.getaddrinfo(@host, @port, nil, :DGRAM).first
        raise IOError unless address

        UDPSocket.open(address.afamily) do |socket|
            written = socket.send(data, 0, address.ip_address, @port)
            raise IOError unless written == data.bytesize
        end
    end

    def self.run(args, input, error)
        raise ArgumentError unless args.size == 4

        Timeout.timeout(TIMEOUT_SECONDS) do
            config = Config.new(read_regular(args[0], MAX_CONFIG)).network
            client = new(config)
            payload = input.read(MAX_PAYLOAD + 1)
            raise ArgumentError unless payload && payload.bytesize <= MAX_PAYLOAD

            data = client.packet(args[1], args[2], args[3], payload)
            client.transmit(data)
        end
        0
    rescue StandardError
        # Do not disclose configuration, PEM, payload or destination in errors.
        error.puts('send_to_monitor: packet preparation or delivery failed')
        1
    end

end

exit(MonitorShellClient.run(ARGV, STDIN, STDERR)) if $PROGRAM_NAME == __FILE__
