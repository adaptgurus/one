#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/../../.."
source src/vmm_mad/remotes/lib/kvm/memory_encryption_guard.sh
# All native effects are stubbed; only a private temporary fixture is written.
root=$(mktemp -d)
trap 'rm -rf -- "$root"' EXIT
attempt=aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee
uuid=11111111-2222-3333-4444-555555555555
fixture_boot=12345678-1234-1234-1234-123456789abc
fixture_runtime=42
fixture_policy=0x7
fixture_state=running
fixture_attempt=$attempt
observed_uuid=$uuid
expected="$uuid LS_NATIVE_LAUNCH_VERIFIED $attempt"
vm="<VM><ID>1</ID><TEMPLATE><MEMORY_ENCRYPTION><TYPE>SEV-ES</TYPE></MEMORY_ENCRYPTION><LS_NATIVE_LAUNCH_ATTEMPT>$attempt</LS_NATIVE_LAUNCH_ATTEMPT></TEMPLATE></VM>"
deployment="$root/deployment.1"
dir="$root/.ls-native-launch-$attempt"
record="$dir/network-post.receipt"
mkdir -m 700 "$dir"
LIBVIRT_URI=fixture:///system
kvm_memory_boot_id() { printf '%s\n' "$fixture_boot"; }
virsh() {
    [[ "$1" == --connect && "$2" == fixture:///system ]] || return 1
    shift 2
    printf '%s\n' "$*" >> "$root/calls"
    case "$1" in
        domuuid) printf '%s\n' "$observed_uuid" ;;
        domid) printf '%s\n' "$fixture_runtime" ;;
        domstate) printf '%s\n' "$fixture_state" ;;
        dumpxml)
            printf '<domain type="kvm"><name>one-1</name><uuid>%s</uuid><launchSecurity type="sev"><policy>%s</policy></launchSecurity><metadata><one:vm xmlns:one="http://opennebula.org/xmlns/libvirt/1.0"><one:launch_attempt>%s</one:launch_attempt></one:vm></metadata></domain>' "$observed_uuid" "$fixture_policy" "$fixture_attempt"
            ;;
        *) echo "unexpected native effect: $*" >&2; return 91 ;;
    esac
}
reject() { if "$@" >/dev/null 2>&1; then echo "unexpected success: $1" >&2; exit 1; fi; }
: > "$root/calls"
reject kvm_memory_final_receipt "$vm" "$deployment" READ "$attempt" ''
test ! -s "$root/calls"
test ! -e "$record"
[[ $(kvm_memory_final_receipt "$vm" "$deployment" COMMIT "$attempt" "$uuid") == "$expected" ]]
before=$(sha256sum "$record")
[[ $(kvm_memory_final_receipt "$vm" "$deployment" READ "$attempt" '') == "$expected" ]]
[[ $(kvm_memory_final_receipt "$vm" "$deployment" COMMIT "$attempt" "$uuid") == "$expected" ]]
[[ $(sha256sum "$record") == "$before" ]]
fixture_runtime=43
reject kvm_memory_final_receipt "$vm" "$deployment" READ "$attempt" ''
reject kvm_memory_final_receipt "$vm" "$deployment" COMMIT "$attempt" "$uuid"
fixture_runtime=42
fixture_boot=22222222-1234-1234-1234-123456789abc
reject kvm_memory_final_receipt "$vm" "$deployment" READ "$attempt" ''
fixture_boot=12345678-1234-1234-1234-123456789abc
fixture_state=paused
reject kvm_memory_final_receipt "$vm" "$deployment" READ "$attempt" ''
fixture_state=running
fixture_policy=0x3
reject kvm_memory_final_receipt "$vm" "$deployment" READ "$attempt" ''
fixture_policy=0x7
fixture_attempt=$uuid
reject kvm_memory_final_receipt "$vm" "$deployment" READ "$attempt" ''
fixture_attempt=$attempt
reject kvm_memory_final_receipt "$vm" "$deployment" READ "$uuid" ''
reject kvm_memory_final_receipt "$vm" "$deployment" READ "$attempt" "$uuid"
[[ $(sha256sum "$record") == "$before" ]]
# All calls must be observations, never native mutation.
if grep -Ev '^(domuuid|domid|dumpxml|domstate) ' "$root/calls"; then exit 1; fi
rm -- "$record"
reject kvm_memory_final_receipt "$vm" "$deployment" READ "$attempt" ''
echo KVM_FINAL_RECEIPT_REGRESSION_PASS
