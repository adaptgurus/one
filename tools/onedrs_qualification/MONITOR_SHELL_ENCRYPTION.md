# Shell monitor encryption repair

The `send_to_monitor` function is used by the qcow2, LVM and Ceph datastore
monitor paths. Native-generated agent configuration places the public PEM
inline in `NETWORK/PUBKEY`; frontend configuration names an absolute PEM path.
The old shell parser truncated inline PEM to its first whitespace-delimited
token and then selected the plaintext branch because that token was not a
readable filename. Its separate encryption loop also split payload whitespace
and used RSA blocks without allowing for PKCS#1 padding.

The function now calls the installed `im/lib/monitord_shell.rb` helper. The
helper parses one bounded `NETWORK` vector, rejects duplicate network or
within-vector fields and malformed configuration, and distinguishes an explicitly empty `PUBKEY` from a key that
cannot be used. It accepts inline PEM or an absolute public-key file through
the already-qualified `MonitorClient.parse_public_key`. It passes binary
payload bytes to the unchanged `MonitorClient#pack` implementation. This keeps
RSA PKCS#1 encryption, compression and base64 framing the same as the ordinary
monitor client. It does not introduce a new cipher, key, trust store or format.
Repeated unrelated top-level driver vectors, as present in the normal native
configuration, remain supported.

The complete datagram is validated before address resolution or UDP creation.
Configured-key, encryption, payload-size, transport and timeout errors return
failure; there is no plaintext fallback or delivery retry. Only explicit
`PUBKEY=""` retains the existing unencrypted mode. The existing configuration
precedence, no-configuration/no-send behavior, success/failure normalization and
object `-1` timestamp remain. Payload whitespace and line endings are retained.

## Installation and limits

The normal `install.sh` directory mapping already installs every file from
`src/im_mad/remotes/lib` except its listed exclusions into
`$VAR_LOCATION/remotes/im/lib`. The new helper is not excluded. The shared shell
script remains installed at both `$LIB_LOCATION/sh/scripts_common.sh` and
`$VAR_LOCATION/remotes/scripts_common.sh`. The function resolves the helper
relative to the remotes script first, then at
`$ONE_LOCAL_VAR/remotes/im/lib/monitord_shell.rb` for the frontend layout.
Neither message data nor configuration selects an executable path.

The final native package's measured member contract must include the new
`/var/lib/one/remotes/im/lib/monitord_shell.rb` payload and the changed copies of
`scripts_common.sh`. This source change does not modify an installed package,
agent overlay or running service. Actual package installation and monitoring
acceptance are separate release gates.

Configuration is bounded to 64 KiB, a public key to the existing 16 KiB parser
limit, input payload to 1 MiB, and the completed UDP datagram to 65,507 bytes.
The helper has one five-second preparation/delivery deadline. It emits a fixed
failure message without configuration, key, payload or destination data.

## Source qualification

Run these commands from the source root:

```sh
bash -n src/mad/sh/scripts_common.sh
ruby -c src/im_mad/remotes/lib/monitord_shell.rb
ruby tools/onedrs_qualification/monitor_public_key_test.rb
ruby tools/onedrs_qualification/monitor_shell_test.rb
ruby tools/onedrs_qualification/monitor_shell_entrypoint_test.rb
```

The shared key tests cover both public encodings and exact identity. The helper
tests capture address resolution and UDP delivery, decrypt only ephemeral
test-key ciphertext, preserve binary/block-boundary payloads, and prove that
invalid configuration or delivery failures cannot select plaintext or retry.
The shell entry-point tests execute the actual function with only its three
configuration roots remapped into an owned temporary directory. They capture
transport and exercise the normal frontend and remote installation layouts.
No real socket, monitor service, native API or production key is used.

The same entry-point test can be copied unchanged into an isolated copy of the
original source and run with `--legacy`. That mode records the old inline-key
plaintext failure as a retained regression reproduction. It is never an
acceptance result for the repaired source. All of these source checks remain
supplemental to genuine live monitoring and end-to-end OneDRS acceptance.
