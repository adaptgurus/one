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

require 'socket'
require 'base64'
require 'zlib'
require 'openssl'

#-------------------------------------------------------------------------------
#  This class represents a monitord client. It handles udp and tcp connections
#  and send update messages to monitord
#-------------------------------------------------------------------------------
class MonitorClient

    # The monitor configuration contains the public PEM file verbatim. OpenSSL
    # exports RSA public keys in either PKCS#1 or SubjectPublicKeyInfo form.
    # Accept those two public encodings without changing the RSA key or the
    # encryption used by pack. Reject private keys, extra frames and trailing DER.
    def self.parse_public_key(pem)
        invalid = 'Monitor public key must be one PKCS#1 or SPKI RSA public key'

        raise ArgumentError, invalid unless pem.is_a?(String) && pem.bytesize <= 16_384

        frame = /\A[ \t\r\n]*-----BEGIN (RSA PUBLIC KEY|PUBLIC KEY)-----[ \t\r\n]+([A-Za-z0-9+\/= \t\r\n]+?)[ \t\r\n]+-----END \1-----[ \t\r\n]*\z/.match(pem)
        raise ArgumentError, invalid unless frame

        body = frame[2].delete(" \t\r\n")
        der = Base64.strict_decode64(body)
        raise ArgumentError, invalid unless Base64.strict_encode64(der) == body

        normalized = "-----BEGIN #{frame[1]}-----\n#{body}\n-----END #{frame[1]}-----\n"
        key = OpenSSL::PKey.read(normalized)
        unless key.is_a?(OpenSSL::PKey::RSA) && !key.private? && key.n > 0 && key.e > 1
            raise ArgumentError, invalid
        end

        canonical = if frame[1] == 'PUBLIC KEY'
                        key.public_to_der
                    else
                        OpenSSL::ASN1::Sequence.new([
                            OpenSSL::ASN1::Integer.new(key.n),
                            OpenSSL::ASN1::Integer.new(key.e)
                        ]).to_der
                    end
        raise ArgumentError, invalid unless canonical == der

        key
    rescue ArgumentError, OpenSSL::OpenSSLError
        raise ArgumentError, invalid
    end

    # Defined in src/monitor/include/MonitorDriverMessages.h
    MESSAGE_TYPES = ['MONITOR_VM', 'MONITOR_HOST', 'SYSTEM_HOST', 'BEACON_HOST', 'STATE_VM',
                     'EXEC_VM', 'START_MONITOR', 'STOP_MONITOR'].freeze

    MESSAGE_STATUS = { true =>'SUCCESS', false => 'FAILURE' }.freeze

    MESSAGE_TYPES.each do |mt|
        define_method("#{mt}_udp".downcase.to_sym) do |rc, payload|
            msg = "#{mt} #{MESSAGE_STATUS[rc]} #{@hostid} " \
                  "#{Time.now.to_i} #{pack(payload)}"
            @socket_udp.send(msg, 0, @host, @port)
        end

        define_method("#{mt}_tcp".downcase.to_sym) do |rc, payload|
            msg = "#{mt} #{MESSAGE_STATUS[rc]} #{@hostid} " \
                  "#{Time.now.to_i} #{pack(payload)}"

            socket_tcp = TCPSocket.new(@host, @port)
            socket_tcp.send(msg, 0)
            socket_tcp.close
        end
    end

    # Options to create a monitord client
    # :host [:String] to send the messages to
    # :port [:String] of monitord server
    # :hostid [:String] OpenNebula ID of this host
    # :pubkey [:String] public key to encrypt messages
    def initialize(server, port, id, opt = {})
        @opts = {
            :pubkey => nil
        }.merge opt

        addr = Socket.getaddrinfo(server, port)[0]

        @family = addr[0]
        @host   = addr[3]
        @port   = addr[1]

        @socket_udp = UDPSocket.new(@family)

        @pubkey = @opts[:pubkey]

        @hostid = id
    end

    private

    # Formats message payload to send over the wire
    def pack(data)
        if @pubkey
            block_size = @pubkey.n.num_bytes - 11

            edata = ''
            index = 0

            loop do
                break if index >= data.length

                edata << @pubkey.public_encrypt(data[index, block_size])

                index += block_size
            end

            data = edata
        end

        zdata = Zlib::Deflate.deflate(data, Zlib::BEST_COMPRESSION)
        Base64.strict_encode64(zdata)
    end

end
