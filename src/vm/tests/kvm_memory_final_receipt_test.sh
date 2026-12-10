#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/../../.."
source src/vmm_mad/remotes/lib/kvm/memory_encryption_guard.sh
# Run by the independent offline namespace gate: real control ports denied.
root=$(mktemp -d)
trap 'rm -rf -- "$root"' EXIT
attempt=aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee
uuid=11111111-2222-3333-4444-555555555555
generation=CCV2:1:7:100:1:DEPLOY
fixture_boot=12345678-1234-1234-1234-123456789abc
fixture_runtime=42
fixture_policy=0x7
fixture_state=running
fixture_attempt=$attempt
fixture_generation=$generation
observed_uuid=$uuid
expected="$generation $uuid LS_NATIVE_LAUNCH_VERIFIED $attempt"
vm="<VM><ID>1</ID><CONFIDENTIAL_NATIVE_ACTION>1:DEPLOY:PENDING</CONFIDENTIAL_NATIVE_ACTION><CONFIDENTIAL_NATIVE_ACTION_PLACEMENT>$generation</CONFIDENTIAL_NATIVE_ACTION_PLACEMENT><TEMPLATE><OS><UUID>$uuid</UUID></OS><MEMORY_ENCRYPTION><TYPE>SEV-ES</TYPE></MEMORY_ENCRYPTION><LS_NATIVE_LAUNCH_ATTEMPT>$attempt</LS_NATIVE_LAUNCH_ATTEMPT></TEMPLATE><HISTORY_RECORDS><HISTORY><SEQ>1</SEQ><HID>7</HID><STIME>100</STIME></HISTORY></HISTORY_RECORDS></VM>"
mkdir -m 700 "$root/1"
deployment="$root/1/deployment.1"
dir="$root/1/.ls-native-launch-$attempt"
record="$dir/network-post.receipt"
mkdir -m 700 "$dir"
(umask 077; printf '%s %s %s %s\n' "$generation" "$uuid" "$attempt" "$(stat -c '%d:%i' "$root/1")" > "$dir/intent")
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
            printf '<domain type="kvm"><name>one-1</name><uuid>%s</uuid><launchSecurity type="sev"><policy>%s</policy></launchSecurity><metadata><one:vm xmlns:one="http://opennebula.org/xmlns/libvirt/1.0"><one:launch_attempt>%s</one:launch_attempt><one:confidential_generation>%s</one:confidential_generation></one:vm></metadata></domain>' "$observed_uuid" "$fixture_policy" "$fixture_attempt" "$fixture_generation"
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
intent_before=$(sha256sum "$dir/intent")
[[ $(kvm_memory_final_receipt "$vm" "$deployment" READ "$attempt" '') == "$expected" ]]
[[ $(kvm_memory_final_receipt "$vm" "$deployment" COMMIT "$attempt" "$uuid") == "$expected" ]]
ln -s "$root" "$root/alias"
[[ $(kvm_memory_final_receipt "$vm" "$root/alias/1/deployment.1" READ "$attempt" '') == "$expected" ]]
for badpath in "$root/1/../1/deployment.1" "$root/1/./deployment.1" "$root/1/deployment.2" "$root/2/deployment.1"; do
    reject kvm_memory_final_receipt "$vm" "$badpath" READ "$attempt" ''
done
for unsafe_mode in 644 666; do
    chmod "$unsafe_mode" "$record"
    reject kvm_memory_final_receipt "$vm" "$deployment" READ "$attempt" ''
done
chmod 600 "$record"
ln "$record" "$root/receipt-link"
reject kvm_memory_final_receipt "$vm" "$deployment" READ "$attempt" ''
rm "$root/receipt-link"
ln "$dir/intent" "$root/intent-link"
reject kvm_memory_final_receipt "$vm" "$deployment" READ "$attempt" ''
rm "$root/intent-link"
chmod 777 "$root/1"
reject kvm_memory_final_receipt "$vm" "$deployment" READ "$attempt" ''
chmod 700 "$root/1"
reject kvm_memory_final_receipt "${vm/<UUID>$uuid<\/UUID>/<UUID>$uuid<\/UUID><UUID>$uuid<\/UUID>}" "$deployment" READ "$attempt" ''
reject kvm_memory_final_receipt "${vm/<ID>1<\/ID>/<ID>2<\/ID>}" "$deployment" READ "$attempt" ''
reject kvm_memory_final_receipt "${vm/DEPLOY:PENDING/DEPLOY:UNKNOWN}" "$deployment" READ "$attempt" ''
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
fixture_generation=CCV2:1:8:100:1:DEPLOY
reject kvm_memory_final_receipt "$vm" "$deployment" READ "$attempt" ''
fixture_generation=$generation
reject kvm_memory_final_receipt "$vm" "$deployment" READ "$uuid" ''
reject kvm_memory_final_receipt "$vm" "$deployment" READ "$attempt" "$uuid"
[[ $(sha256sum "$record") == "$before" && $(sha256sum "$dir/intent") == "$intent_before" ]]
# An exact copied receipt cannot acquire custody in a different directory.
mkdir -p "$root/moved/1"
chmod 700 "$root/moved/1"
cp -a "$dir" "$root/moved/1/"
reject kvm_memory_final_receipt "$vm" "$root/moved/1/deployment.1" READ "$attempt" ''
# Every native call is an observation. No create/resume/cancel/cleanup exists.
if grep -Ev '^(domuuid|domid|dumpxml|domstate) ' "$root/calls"; then exit 1; fi
rm -- "$record"
reject kvm_memory_final_receipt "$vm" "$deployment" READ "$attempt" ''
echo KVM_FINAL_JOINED_RECEIPT_REGRESSION_PASS
