#!/bin/bash
set -euo pipefail
# Entire fixture is source/XML plus a local function stub. Never invoke libvirt.
cd "$(dirname "$0")/../../.."
source src/vmm_mad/remotes/lib/kvm/memory_encryption_guard.sh
fail() { echo "FAIL: $*" >&2; exit 1; }
reject() { if "$@" >/dev/null 2>&1; then fail "unexpected success: $1"; fi; }
fixture_uuid=11111111-2222-3333-4444-555555555555
foreign=99999999-2222-3333-4444-555555555555
attempt=aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee
generation=CCV2:0:7:100:1:DEPLOY
metadata="<metadata><one:vm xmlns:one='http://opennebula.org/xmlns/libvirt/1.0'><one:launch_attempt>$attempt</one:launch_attempt><one:confidential_generation>$generation</one:confidential_generation></one:vm></metadata>"
ordinary='<domain type="kvm"><name>one-1</name></domain>'
sev='<launchSecurity type="sev"><policy>0x00000003</policy></launchSecurity>'
es='<launchSecurity type="sev"><policy>0x00000007</policy></launchSecurity>'
domain() { printf '<domain type="kvm"><name>one-1</name><uuid>%s</uuid>%s%s</domain>' "$fixture_uuid" "$1" "$metadata"; }
vm() { printf '<VM><ID>1</ID><TEMPLATE>%s</TEMPLATE></VM>' "$1"; }
[[ $(kvm_memory_intent "$(vm '')") == 'one-1 NONE' ]] || fail ordinary
[[ $(kvm_memory_intent "$(vm '<MEMORY_ENCRYPTION><TYPE>SEV</TYPE></MEMORY_ENCRYPTION>')") == 'one-1 SEV' ]] || fail sev
[[ $(kvm_memory_intent "$(vm '<MEMORY_ENCRYPTION><TYPE>SEV-ES</TYPE></MEMORY_ENCRYPTION>')") == 'one-1 SEV-ES' ]] || fail es
for fields in '<IMPORTED>YES</IMPORTED>' '<MEMORY_ENCRYPTION>SEV</MEMORY_ENCRYPTION>' '<MEMORY_ENCRYPTION><TYPE>TDX</TYPE></MEMORY_ENCRYPTION>' '<MEMORY_ENCRYPTION><TYPE>SEV</TYPE><TYPE>SEV-ES</TYPE></MEMORY_ENCRYPTION>' '<MEMORY_ENCRYPTION><TYPE>SEV</TYPE>junk</MEMORY_ENCRYPTION>' '<MEMORY_ENCRYPTION><TYPE>SEV</TYPE></MEMORY_ENCRYPTION><PCI/>'; do
    reject kvm_memory_intent "$(vm "$fields")"
done
reject kvm_memory_intent '<VM><ID>2147483648</ID><TEMPLATE/></VM>'
reject kvm_memory_intent '<VM><ID>1</ID><ID>2</ID><TEMPLATE/></VM>'
reject kvm_memory_intent '<!DOCTYPE VM [<!ENTITY e "1">]><VM><ID>&e;</ID><TEMPLATE/></VM>'
kvm_memory_domain_matches "$ordinary" one-1 NONE ''
kvm_memory_domain_matches "$(domain "$sev")" one-1 SEV "$fixture_uuid" "$attempt" 3 "$generation"
kvm_memory_domain_matches "$(domain "$es")" one-1 SEV-ES "$fixture_uuid" "$attempt" 7 "$generation"
kvm_memory_domain_matches "$(domain '<launchSecurity type="sev"><policy>0x7</policy><cbitpos>47</cbitpos><reducedPhysBits>1</reducedPhysBits></launchSecurity>')" one-1 SEV-ES "$fixture_uuid" "$attempt" 7 "$generation"
reject kvm_memory_domain_matches "$ordinary" one-1 SEV ''
reject kvm_memory_domain_matches "$(domain "$sev")" one-1 SEV-ES "$fixture_uuid" "$attempt" 7 "$generation"
reject kvm_memory_domain_matches "$(domain "$sev$es")" one-1 SEV "$fixture_uuid" "$attempt" 3 "$generation"
reject kvm_memory_domain_matches "$(domain "$sev")" one-2 SEV "$fixture_uuid" "$attempt" 3 "$generation"
reject kvm_memory_domain_matches "$(domain "$sev")" one-1 SEV "$foreign" "$attempt" 3 "$generation"
reject kvm_memory_domain_matches "$(domain "$sev")" one-1 NONE "$fixture_uuid"
reject kvm_memory_domain_matches '<domain><name>one-1</name><uuid/><uuid/></domain>' one-1 NONE ''
reject kvm_memory_domain_matches '<domain xmlns:q="http://libvirt.org/schemas/domain/qemu/1.0"><name>one-1</name><q:override/></domain>' one-1 NONE ''
reject kvm_memory_domain_matches '<domain><name>one-1</name>' one-1 NONE ''

tmp=$(mktemp -d)
trap 'rm -f "$tmp/calls"; rmdir "$tmp"' EXIT
calls="$tmp/calls"
LIBVIRT_URI=fixture:///system
error_message() { printf '%s\n' "$*" >&2; }
fixture=ok
virsh() {
    [[ "$1" == --connect && "$2" == fixture:///system ]] || fail "unexpected URI"
    shift 2
    printf '%s\n' "$*" >> "$calls"
    case "$1" in
        create) [[ "$fixture" != create_failure ]] ;;
        domuuid) if [[ "$fixture" == uuid_failure ]]; then return 1; fi; printf '%s\n' "$fixture_uuid" ;;
        dumpxml)
            case "$fixture" in
                xml_failure) return 1 ;;
                wrong_policy) domain "$sev" ;;
                wrong_uuid) printf '<domain><name>one-1</name><uuid>%s</uuid>%s</domain>' "$foreign" "$es" ;;
                *) domain "$es" ;;
            esac ;;
        domstate)
            if [[ "$fixture" == not_paused ]]; then
                echo running
            elif grep -q '^resume' "$calls" && [[ "$fixture" != post_resume_paused ]]; then
                echo running
            else
                echo paused
            fi
            ;;
        resume) [[ "$fixture" != resume_failure ]] ;;
        *) fail "unexpected native effect $1" ;;
    esac
}
: > "$calls"
[[ $(kvm_memory_create fixture.xml one-1 NONE '') == "$fixture_uuid" ]] || fail ordinary_create
grep -qx 'create fixture.xml' "$calls"
! grep -q '^resume\|^dumpxml' "$calls" || fail ordinary_effect
: > "$calls"
[[ $(kvm_memory_create fixture.xml one-1 SEV-ES "$fixture_uuid" "$attempt" 7 "$generation") == "$fixture_uuid" ]] || fail protected_create
grep -qx 'create fixture.xml --paused' "$calls"
grep -qx "dumpxml $fixture_uuid" "$calls"
grep -qx "domstate $fixture_uuid" "$calls"
grep -qx "resume $fixture_uuid" "$calls"
for fixture in create_failure uuid_failure xml_failure wrong_policy wrong_uuid not_paused; do
    : > "$calls"
    reject kvm_memory_create fixture.xml one-1 SEV-ES "$fixture_uuid" "$attempt" 7 "$generation"
    ! grep -q '^resume' "$calls" || fail "unexpected resume: $fixture"
done
fixture=resume_failure
: > "$calls"
reject kvm_memory_create fixture.xml one-1 SEV-ES "$fixture_uuid" "$attempt" 7 "$generation"
[[ $(grep -c '^resume' "$calls") == 1 ]] || fail "unsafe repeat resume"
fixture=post_resume_paused
: > "$calls"
reject kvm_memory_create fixture.xml one-1 SEV-ES "$fixture_uuid" "$attempt" 7 "$generation"
[[ $(grep -c '^resume' "$calls") == 1 ]] || fail "post-resume failure"
attempt=aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee
[[ $(kvm_memory_attempt "$(vm "<LS_NATIVE_LAUNCH_ATTEMPT>$attempt</LS_NATIVE_LAUNCH_ATTEMPT>")" SEV) == "$attempt" ]] || fail attempt
reject kvm_memory_attempt "$(vm '')" SEV
reject kvm_memory_attempt "$(vm "<LS_NATIVE_LAUNCH_ATTEMPT>$attempt</LS_NATIVE_LAUNCH_ATTEMPT>")" NONE
protected_xml="$(domain "$es")"
kvm_memory_domain_matches "$protected_xml" one-1 SEV-ES "$fixture_uuid" "$attempt" 7 "$generation"
reject kvm_memory_domain_matches "$protected_xml" one-1 SEV-ES "$fixture_uuid" "$foreign" 7 "$generation"
reject kvm_memory_domain_matches "$protected_xml" one-1 SEV-ES "$fixture_uuid" "$attempt" 7 CCV2:0:8:100:1:DEPLOY
reject kvm_memory_domain_matches "$protected_xml" one-1 SEV-ES "$fixture_uuid" "$attempt" 7 ''
reject kvm_memory_domain_matches "$protected_xml" one-1 SEV-ES "$fixture_uuid" "$attempt" f "$generation"
recovery="$(domain '<launchSecurity type="sev"><policy>0xf</policy></launchSecurity>')"
kvm_memory_domain_matches "$recovery" one-1 SEV-ES "$fixture_uuid" "$attempt" f "$generation"
reject kvm_memory_domain_matches "$recovery" one-1 SEV-ES "$fixture_uuid" "$attempt" 7 "$generation"
echo KVM_NATIVE_HOST_GUARD_FIXTURES_PASS
