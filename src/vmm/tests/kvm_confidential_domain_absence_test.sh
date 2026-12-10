#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Source fixture: all libvirt operations are mocked; no live VM mutation.
set -e
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
source "$ROOT/mad/sh/scripts_common.sh"
# The ordinary absence helper still supports the configured connection;
# protected lifecycle must independently require the qualified local URI.
LIBVIRT_URI="qemu:///system"
kvm_confidential_local_connection
LIBVIRT_URI="qemu:///fixture"
! kvm_confidential_local_connection
id="12345678-1234-1234-1234-123456789abc"
expected="one-123"
mock_mode=absent
virsh() {
    case "$mock_mode" in
        unavailable) return 1 ;;
    esac
    case "$*" in
        *"list --all --uuid")
            case "$mock_mode" in
                present|wrong_name) printf '%s\n' "$id" ;;
            esac ;;
        *"list --all --name")
            case "$mock_mode" in
                present|name_conflict) printf '%s\n' "$expected" ;;
                wrong_name) printf '%s\n' "one-456" ;;
                name_unavailable) return 1 ;;
            esac ;;
        *"domname "*)
            if [ "$mock_mode" = "present" ]; then printf '%s\n' "$expected"; else printf '%s\n' "one-456"; fi ;;
        *) return 1 ;;
    esac
    return 0
}
expect() {
    local want="$1" actual=0
    kvm_domain_absence "$id" "$expected" || actual=$?
    [ "$want" = "$actual" ]
}
expect 0
mock_mode=present; expect 1
mock_mode=wrong_name; expect 2
mock_mode=name_conflict; expect 2
mock_mode=unavailable; expect 2
mock_mode=name_unavailable; expect 2

# Failure to read a present domain is never permission to destroy it.
virsh() {
    [[ "$*" == "--connect $LIBVIRT_URI --readonly dumpxml $id" ]] || return 99
    [ "$read_result" = ok ] || return 1
    printf '%s\n' "$fixture_xml"
}
read_result=ok
original="<domain><name>$expected</name><uuid>$id</uuid><features><acpi/></features></domain>"
fixture_xml="$original"
[ "$(kvm_protected_stopping_xml "$id" "$expected")" = "$original" ]
read_result=unavailable
if kvm_protected_stopping_xml "$id" "$expected" >/dev/null 2>&1; then exit 1; fi
read_result=ok
for fixture_xml in '' '<domain>' "<domain><uuid>$id</uuid></domain>" \
    "<domain><name>one-456</name><uuid>$id</uuid></domain>" \
    "<domain><name>$expected</name><uuid>$id</uuid><uuid>$id</uuid></domain>" \
    "<domain><name>$expected</name><uuid>00000000-0000-0000-0000-000000000000</uuid></domain>" \
    "<domain><name>$expected</name><uuid>$id</uuid><metadata><custody xmlns='urn:layersentry:onedrs:shared-security:1'/></metadata></domain>"; do
    if kvm_protected_stopping_xml "$id" "$expected" >/dev/null 2>&1; then exit 1; fi
done
