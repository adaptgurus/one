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
