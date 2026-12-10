#!/bin/bash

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

# LAYERSENTRY_CCV1_REMOTE_CONTRACT=2
# Host-side native launch configuration guard, not hardware attestation.
# Do not emit the original native template or domain XML.
kvm_memory_xpath()
{
    local xml=$1 expression=$2
    [[ "$xml" != *'<!DOCTYPE'* ]] || return 1
    printf '%s' "$xml" | xmllint --nonet --xpath "$expression" - 2>/dev/null
}

kvm_memory_intent()
{
    local xml=$1 identity encryption imported pci
    identity=$(kvm_memory_xpath "$xml" 'string(/VM/ID)') || return 1
    [[ "$identity" =~ ^(0|[1-9][0-9]{0,9})$ ]] || return 1
    [[ $(kvm_memory_xpath "$xml" 'count(/VM/ID) = 1 and count(/VM/ID/*) = 0 and count(/VM/TEMPLATE) = 1') == true ]] || return 1

    (( identity <= 2147483647 )) || return 1

    imported=$(kvm_memory_xpath "$xml" 'count(/VM/TEMPLATE/IMPORTED)') || return 1
    case "$imported" in
        0) ;;
        1) [[ $(kvm_memory_xpath "$xml" 'count(/VM/TEMPLATE/IMPORTED/*) = 0 and /VM/TEMPLATE/IMPORTED = "NO"') == true ]] || return 1 ;;
        *) return 1 ;;
    esac

    [[ $(kvm_memory_xpath "$xml" 'count(/VM/*[translate(local-name(),"abcdefghijklmnopqrstuvwxyz","ABCDEFGHIJKLMNOPQRSTUVWXYZ")="TEMPLATE"])') == 1 ]] || return 1
    encryption=$(kvm_memory_xpath "$xml" 'count(/VM/TEMPLATE/MEMORY_ENCRYPTION)') || return 1
    [[ $(kvm_memory_xpath "$xml" 'count(/VM/TEMPLATE/*[translate(local-name(),"abcdefghijklmnopqrstuvwxyz","ABCDEFGHIJKLMNOPQRSTUVWXYZ")="MEMORY_ENCRYPTION"])') == "$encryption" ]] || return 1
    case "$encryption" in
        0) encryption=NONE ;;
        1)
            [[ $(kvm_memory_xpath "$xml" 'count(/VM/TEMPLATE/MEMORY_ENCRYPTION/*) = 1 and count(/VM/TEMPLATE/MEMORY_ENCRYPTION/TYPE) = 1 and count(/VM/TEMPLATE/MEMORY_ENCRYPTION/@* | /VM/TEMPLATE/MEMORY_ENCRYPTION/TYPE/@* | /VM/TEMPLATE/MEMORY_ENCRYPTION/TYPE/*) = 0 and count(/VM/TEMPLATE/MEMORY_ENCRYPTION/text()[normalize-space(.)!=""]) = 0') == true ]] || return 1
            encryption=$(kvm_memory_xpath "$xml" 'string(/VM/TEMPLATE/MEMORY_ENCRYPTION/TYPE)') || return 1
            [[ "$encryption" == SEV || "$encryption" == SEV-ES ]] || return 1
            ;;
        *) return 1 ;;
    esac

    if [[ "$encryption" != NONE ]]; then
        pci=$(kvm_memory_xpath "$xml" 'count(/VM/TEMPLATE/PCI)') || return 1
        [[ "$pci" == 0 ]] || return 1
    fi

    printf '%s %s\n' "one-$identity" "$encryption"
}

kvm_memory_attempt()
{
    local xml=$1 mode=$2 count value
    count=$(kvm_memory_xpath "$xml" 'count(/VM/TEMPLATE/LS_NATIVE_LAUNCH_ATTEMPT)') || return 1
    [[ $(kvm_memory_xpath "$xml" 'count(/VM/TEMPLATE/*[translate(local-name(),"abcdefghijklmnopqrstuvwxyz","ABCDEFGHIJKLMNOPQRSTUVWXYZ")="LS_NATIVE_LAUNCH_ATTEMPT"])') == "$count" ]] || return 1
    if [[ "$mode" == NONE ]]; then
        [[ "$count" == 0 ]]
        return
    fi
    [[ "$count" == 1 && $(kvm_memory_xpath "$xml" 'count(/VM/TEMPLATE/LS_NATIVE_LAUNCH_ATTEMPT/* | /VM/TEMPLATE/LS_NATIVE_LAUNCH_ATTEMPT/@*)') == 0 ]] || return 1
    value=$(kvm_memory_xpath "$xml" 'string(/VM/TEMPLATE/LS_NATIVE_LAUNCH_ATTEMPT)') || return 1
    kvm_memory_uuid_valid "$value" || return 1
    printf '%s' "$value"
}

kvm_memory_uuid_valid()
{
    [[ "$1" =~ ^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$ ]]
}

# Correlate the original confidential action; this is not another launch
# authority. Explicit UNKNOWN/NO_EFFECT/SUCCESS records are never reopened.
kvm_memory_generation_valid()
{
    local generation=$1 tag history host started sequence kind
    [[ "$generation" =~ ^CCV2:(0|[1-9][0-9]{0,9}):(0|[1-9][0-9]{0,9}):[1-9][0-9]{0,11}:[1-9][0-9]{0,15}:DEPLOY$ ]] || return 1
    IFS=: read -r tag history host started sequence kind <<< "$generation"
    (( history <= 2147483647 && host <= 2147483647 && sequence <= 9007199254740991 ))
}

kvm_memory_generation()
{
    local xml=$1 claim placement history host started sequence expected field count
    for field in CONFIDENTIAL_NATIVE_ACTION CONFIDENTIAL_NATIVE_ACTION_PLACEMENT; do
        count=$(kvm_memory_xpath "$xml" "count(/VM/*[translate(local-name(),'abcdefghijklmnopqrstuvwxyz','ABCDEFGHIJKLMNOPQRSTUVWXYZ')='$field'])") || return 1
        [[ "$count" == 1 && $(kvm_memory_xpath "$xml" "count(/VM/$field)") == 1 &&
           $(kvm_memory_xpath "$xml" "count(/VM/$field/@* | /VM/$field/*)") == 0 ]] || return 1
    done
    claim=$(kvm_memory_xpath "$xml" 'string(/VM/CONFIDENTIAL_NATIVE_ACTION)') || return 1
    [[ "$claim" =~ ^[1-9][0-9]{0,15}:DEPLOY:PENDING$ ]] || return 1
    sequence=${claim%%:*}
    [[ $(kvm_memory_xpath "$xml" 'count(/VM/HISTORY_RECORDS)') == 1 ]] || return 1
    for field in SEQ HID STIME; do
        [[ $(kvm_memory_xpath "$xml" "count(/VM/HISTORY_RECORDS/HISTORY[last()]/$field)") == 1 &&
           $(kvm_memory_xpath "$xml" "count(/VM/HISTORY_RECORDS/HISTORY[last()]/$field/@* | /VM/HISTORY_RECORDS/HISTORY[last()]/$field/*)") == 0 ]] || return 1
    done
    history=$(kvm_memory_xpath "$xml" 'string(/VM/HISTORY_RECORDS/HISTORY[last()]/SEQ)') || return 1
    host=$(kvm_memory_xpath "$xml" 'string(/VM/HISTORY_RECORDS/HISTORY[last()]/HID)') || return 1
    started=$(kvm_memory_xpath "$xml" 'string(/VM/HISTORY_RECORDS/HISTORY[last()]/STIME)') || return 1
    expected="CCV2:$history:$host:$started:$sequence:DEPLOY"
    kvm_memory_generation_valid "$expected" || return 1
    placement=$(kvm_memory_xpath "$xml" 'string(/VM/CONFIDENTIAL_NATIVE_ACTION_PLACEMENT)') || return 1
    [[ "$placement" == "$expected" ]] || return 1
    printf '%s' "$expected"
}

kvm_memory_expected_policy()
{
    local xml=$1 mode=$2 count field value expected
    case "$mode" in SEV) expected=3 ;; SEV-ES) expected=7 ;; *) return 1 ;; esac
    count=$(kvm_memory_xpath "$xml" 'count(/VM/USER_TEMPLATE/*[translate(local-name(),"abcdefghijklmnopqrstuvwxyz","ABCDEFGHIJKLMNOPQRSTUVWXYZ")="LAYERSENTRY_CONFIDENTIAL_STAGE"] | /VM/TEMPLATE/*[translate(local-name(),"abcdefghijklmnopqrstuvwxyz","ABCDEFGHIJKLMNOPQRSTUVWXYZ")="LAYERSENTRY_CONFIDENTIAL_STAGE"])') || return 1
    if [[ "$count" != 0 ]]; then
        [[ "$count" == 1 ]] || return 1
        for field in LAYERSENTRY_RECOVERY_SCOPE LAYERSENTRY_CONFIDENTIAL_STAGE LAYERSENTRY_RECOVERY_REQUEST LAYERSENTRY_CONFIDENTIAL_TEMPLATE_RECEIPT; do
            [[ $(kvm_memory_xpath "$xml" "count(/VM/USER_TEMPLATE/*[translate(local-name(),'abcdefghijklmnopqrstuvwxyz','ABCDEFGHIJKLMNOPQRSTUVWXYZ')='$field'] | /VM/TEMPLATE/*[translate(local-name(),'abcdefghijklmnopqrstuvwxyz','ABCDEFGHIJKLMNOPQRSTUVWXYZ')='$field'])") == 1 &&
               $(kvm_memory_xpath "$xml" "count(/VM/USER_TEMPLATE/$field)") == 1 &&
               $(kvm_memory_xpath "$xml" "count(/VM/USER_TEMPLATE/$field/@* | /VM/USER_TEMPLATE/$field/*)") == 0 ]] || return 1
            value=$(kvm_memory_xpath "$xml" "string(/VM/USER_TEMPLATE/$field)") || return 1
            [[ "$value" =~ ^[0-9a-f]{64}$ && "$value" =~ [1-9a-f] ]] || return 1
        done
        case "$mode" in SEV) expected=b ;; SEV-ES) expected=f ;; esac
    fi
    printf '%s' "$expected"
}

kvm_memory_domain_matches()
{
    local xml=$1 name=$2 mode=$3 uuid=$4 attempt=${5:-} expected=${6:-} generation=${7:-} policy actual_uuid uuid_count
    if [[ "$mode" == NONE ]]; then
        [[ -z "$attempt" && -z "$expected" && -z "$generation" ]] || return 1
    else
        kvm_memory_generation_valid "$generation" || return 1
        case "$mode:$expected" in SEV:3|SEV:b|SEV-ES:7|SEV-ES:f) ;; *) return 1 ;; esac
        kvm_memory_uuid_valid "$attempt" || return 1
    fi
    local metadata_path='/domain/metadata/*[local-name()="vm" and namespace-uri()="http://opennebula.org/xmlns/libvirt/1.0"]/*[local-name()="launch_attempt" and namespace-uri()="http://opennebula.org/xmlns/libvirt/1.0"]'
    if [[ -n "$attempt" ]]; then
        kvm_memory_uuid_valid "$attempt" || return 1
        [[ $(kvm_memory_xpath "$xml" "count($metadata_path)") == 1 &&
           $(kvm_memory_xpath "$xml" "count($metadata_path/*)") == 0 &&
           $(kvm_memory_xpath "$xml" "string($metadata_path)") == "$attempt" ]] || return 1
    fi
    local generation_path='/domain/metadata/*[local-name()="vm" and namespace-uri()="http://opennebula.org/xmlns/libvirt/1.0"]/*[local-name()="confidential_generation" and namespace-uri()="http://opennebula.org/xmlns/libvirt/1.0"]'
    if [[ "$mode" != NONE ]]; then
        [[ $(kvm_memory_xpath "$xml" "count($generation_path)") == 1 &&
           $(kvm_memory_xpath "$xml" "count($generation_path/* | $generation_path/@*)") == 0 &&
           $(kvm_memory_xpath "$xml" "string($generation_path)") == "$generation" ]] || return 1
    else
        [[ $(kvm_memory_xpath "$xml" "count($metadata_path | $generation_path)") == 0 ]] || return 1
    fi
    [[ $(kvm_memory_xpath "$xml" 'count(/domain/name) = 1 and count(/domain/name/*) = 0') == true ]] || return 1
    [[ $(kvm_memory_xpath "$xml" 'string(/domain/name)') == "$name" ]] || return 1
    [[ $(kvm_memory_xpath "$xml" 'count(//*[namespace-uri()="http://libvirt.org/schemas/domain/qemu/1.0"]) = 0') == true ]] || return 1

    uuid_count=$(kvm_memory_xpath "$xml" 'count(/domain/uuid)') || return 1
    if [[ "$uuid_count" == 1 ]]; then
        [[ $(kvm_memory_xpath "$xml" 'count(/domain/uuid/*) = 0') == true ]] || return 1
        actual_uuid=$(kvm_memory_xpath "$xml" 'string(/domain/uuid)') || return 1
        kvm_memory_uuid_valid "$actual_uuid" || return 1
        if [[ -n "$uuid" ]]; then
            [[ "$(printf '%s' "$actual_uuid" | tr 'A-F' 'a-f')" == "$(printf '%s' "$uuid" | tr 'A-F' 'a-f')" ]] || return 1
        fi
    elif [[ "$uuid_count" != 0 || -n "$uuid" ]]; then
        return 1
    fi

    case "$mode" in
        NONE)
            [[ $(kvm_memory_xpath "$xml" 'count(//*[local-name()="launchSecurity"])') == 0 ]]
            return
            ;;
        SEV|SEV-ES) ;;
        *) return 1 ;;
    esac

    [[ $(kvm_memory_xpath "$xml" 'count(//*[local-name()="launchSecurity"]) = 1 and count(/domain/launchSecurity) = 1 and /domain/launchSecurity/@type = "sev" and count(/domain/launchSecurity/policy) = 1 and count(/domain/launchSecurity/policy/*) = 0') == true ]] || return 1
    policy=$(kvm_memory_xpath "$xml" 'normalize-space(/domain/launchSecurity/policy)') || return 1

    # libvirt may canonicalize leading zeroes in the hexadecimal policy.
    if [[ "$policy" =~ ^0[xX][0-9a-fA-F]{1,8}$ ]]; then
        [[ $(printf '%d' "$policy") == $((16#$expected)) ]]
    else
        [[ "$policy" == "$((16#$expected))" ]]
    fi
}

# A protected launch remains paused until the exact domain UUID/name, policy
# and paused state are observed. No blind destroy or retry on ambiguity.
kvm_memory_create()
{
    local deployment=$1 name=$2 mode=$3 expected_uuid=$4 attempt=${5:-} policy=${6:-} generation=${7:-} uuid observed state
    if [[ "$mode" != NONE ]]; then
        kvm_memory_generation_valid "$generation" && kvm_memory_uuid_valid "$attempt" || return 1
    fi
    case "$mode" in
        NONE)
            virsh --connect "$LIBVIRT_URI" create "$deployment" >/dev/null || {
                error_message "Could not create native domain; inspect authoritative state before retry."
                return 1
            }
            ;;
        SEV|SEV-ES)
            virsh --connect "$LIBVIRT_URI" create "$deployment" --paused >/dev/null || {
                error_message "NATIVE_LAUNCH_OUTCOME_UNKNOWN: protected create failed; inspect state before retry."
                return 1
            }
            ;;
        *) return 1 ;;
    esac

    uuid=$(virsh --connect "$LIBVIRT_URI" domuuid "$name") || {
        error_message "NATIVE_LAUNCH_OUTCOME_UNKNOWN: domain UUID unavailable."
        return 1
    }
    if ! kvm_memory_uuid_valid "$uuid" ||
       { [[ -n "$expected_uuid" ]] && [[ "$(printf '%s' "$uuid" | tr 'A-F' 'a-f')" != "$(printf '%s' "$expected_uuid" | tr 'A-F' 'a-f')" ]]; }; then
        error_message "NATIVE_LAUNCH_OUTCOME_UNKNOWN: domain UUID mismatch."
        return 1
    fi

    if [[ "$mode" != NONE ]]; then
        observed=$(virsh --connect "$LIBVIRT_URI" dumpxml "$uuid") || {
            error_message "NATIVE_LAUNCH_OUTCOME_UNKNOWN: protected domain XML unavailable; not resumed."
            return 1
        }
        state=$(LC_ALL=C virsh --connect "$LIBVIRT_URI" domstate "$uuid") || {
            error_message "NATIVE_LAUNCH_OUTCOME_UNKNOWN: protected domain state unavailable; not resumed."
            return 1
        }
        if [[ "$state" != paused ]] || ! kvm_memory_domain_matches "$observed" "$name" "$mode" "$uuid" "$attempt" "$policy" "$generation"; then
            error_message "NATIVE_LAUNCH_OUTCOME_UNKNOWN: protected launch readback mismatch; not resumed."
            return 1
        fi
        if ! virsh --connect "$LIBVIRT_URI" resume "$uuid" >/dev/null; then
            error_message "NATIVE_LAUNCH_OUTCOME_UNKNOWN: protected resume outcome unverified."
            return 1
        fi
        observed=$(virsh --connect "$LIBVIRT_URI" dumpxml "$uuid") || {
            error_message "NATIVE_LAUNCH_OUTCOME_UNKNOWN: post-resume domain XML unavailable."
            return 1
        }
        state=$(LC_ALL=C virsh --connect "$LIBVIRT_URI" domstate "$uuid") || {
            error_message "NATIVE_LAUNCH_OUTCOME_UNKNOWN: post-resume domain state unavailable."
            return 1
        }
        if [[ "$state" != running ]] || ! kvm_memory_domain_matches "$observed" "$name" "$mode" "$uuid" "$attempt" "$policy" "$generation"; then
            error_message "NATIVE_LAUNCH_OUTCOME_UNKNOWN: post-resume launch verification mismatch."
            return 1
        fi
    fi
    printf '%s\n' "$uuid"
}

# History::non_persistent_data fixes the numeric VM ID and history suffix
# below the server-owned datastore base. Resolve supported base aliases once.
kvm_memory_deployment_parent()
{
    local vm=$1 deployment=$2 identity sequence parent resolved cursor owner group mode current_uid current_gid
    [[ "$deployment" == /* && "$deployment" != */../* && "$deployment" != */./* && "$deployment" != */.. && "$deployment" != */. ]] || return 1
    identity=$(kvm_memory_xpath "$vm" 'string(/VM/ID)') || return 1
    sequence=$(kvm_memory_xpath "$vm" 'string(/VM/HISTORY_RECORDS/HISTORY[last()]/SEQ)') || return 1
    [[ "$identity" =~ ^(0|[1-9][0-9]{0,9})$ && "$sequence" =~ ^(0|[1-9][0-9]{0,9})$ ]] || return 1
    (( identity <= 2147483647 && sequence <= 2147483647 )) || return 1
    [[ $(kvm_memory_xpath "$vm" 'count(/VM/ID) = 1 and count(/VM/ID/@* | /VM/ID/*) = 0 and count(/VM/HISTORY_RECORDS) = 1 and count(/VM/HISTORY_RECORDS/HISTORY[last()]/SEQ) = 1 and count(/VM/HISTORY_RECORDS/HISTORY[last()]/SEQ/@* | /VM/HISTORY_RECORDS/HISTORY[last()]/SEQ/*) = 0') == true ]] || return 1
    parent=$(dirname -- "$deployment") || return 1
    [[ $(basename -- "$deployment") == "deployment.$sequence" && $(basename -- "$parent") == "$identity" ]] || return 1
    resolved=$(readlink -e -- "$parent") || return 1
    [[ "$resolved" == /* && -d "$resolved" && $(basename -- "$resolved") == "$identity" ]] || return 1
    current_uid=$(id -u) || return 1
    current_gid=$(id -g) || return 1
    cursor=$resolved
    while :; do
        read -r owner group mode <<< "$(stat -c '%u %g %a' -- "$cursor")" || return 1
        [[ "$owner" == 0 || "$owner" == "$current_uid" ]] || return 1
        [[ "$mode" =~ ^[0-7]{3,4}$ ]] || return 1
        # The original native group can own writable datastore directories.
        # A root-owned sticky ancestor protects another owner's child inode.
        if (( (8#$mode & 0002) != 0 )); then
            [[ "$owner" == 0 ]] && (( (8#$mode & 01000) != 0 )) || return 1
        fi
        if (( (8#$mode & 0020) != 0 )); then
            [[ "$group" == "$current_gid" ]] || return 1
        fi
        [[ "$cursor" == / ]] && break
        cursor=$(dirname -- "$cursor") || return 1
    done
    [[ $(readlink -e -- "$parent") == "$resolved" ]] || return 1
    printf '%s' "$resolved"
}

# Original host boot identity. A receipt from an earlier boot or a different
# host is not current launch evidence, even on shared storage.
kvm_memory_boot_id()
{
    cat /proc/sys/kernel/random/boot_id
}

# Read-only exact live identity and policy. Runtime ID guards against
# accidental reuse of a domain UUID after a destroy/recreate.
kvm_memory_live_identity()
{
    local name=$1 mode=$2 attempt=$3 policy=$4 generation=$5 uuid observed state runtime boot
    boot=$(kvm_memory_boot_id) || return 1
    kvm_memory_uuid_valid "$boot" || return 1
    [[ "$boot" != 00000000-0000-0000-0000-000000000000 ]] || return 1
    uuid=$(virsh --connect "$LIBVIRT_URI" domuuid "$name") || return 1
    kvm_memory_uuid_valid "$uuid" || return 1
    uuid=${uuid,,}
    runtime=$(virsh --connect "$LIBVIRT_URI" domid "$uuid") || return 1
    [[ "$runtime" =~ ^[1-9][0-9]{0,9}$ ]] || return 1
    observed=$(virsh --connect "$LIBVIRT_URI" dumpxml "$uuid") || return 1
    state=$(LC_ALL=C virsh --connect "$LIBVIRT_URI" domstate "$uuid") || return 1
    [[ "$state" == running ]] || return 1
    kvm_memory_domain_matches "$observed" "$name" "$mode" "$uuid" "$attempt" "$policy" "$generation" || return 1
    [[ $(virsh --connect "$LIBVIRT_URI" domid "$uuid") == "$runtime" &&
       $(kvm_memory_boot_id) == "$boot" ]] || return 1
    printf '%s %s %s %s %s\n' "$uuid" "$attempt" "$boot" "$runtime" "$generation"
}

# COMMIT follows the original native network post-boot operation.
# READ only verifies the existing durable receipt and current live identity.
kvm_memory_final_receipt()
{
    local vm=$1 deployment=$2 operation=$3 attempt=$4 expected=$5
    local intent name mode observed_attempt generation policy observed_generation parent directory_identity dir record identity uuid token boot runtime saved tmp size
    [[ $# == 5 ]] || return 1
    kvm_memory_uuid_valid "$attempt" || return 1
    [[ "$deployment" == /* ]] || return 1
    intent=$(kvm_memory_intent "$vm") || return 1
    read -r name mode <<< "$intent"
    [[ "$mode" == SEV || "$mode" == SEV-ES ]] || return 1
    observed_attempt=$(kvm_memory_attempt "$vm" "$mode") || return 1
    [[ "$observed_attempt" == "$attempt" ]] || return 1
    generation=$(kvm_memory_generation "$vm") || return 1
    policy=$(kvm_memory_expected_policy "$vm" "$mode") || return 1
    parent=$(kvm_memory_deployment_parent "$vm" "$deployment") || return 1
    directory_identity=$(stat -c '%d:%i' -- "$parent") || return 1
    dir="$parent/.ls-native-launch-$attempt"
    [[ -d "$dir" && ! -L "$dir" && -O "$dir" ]] || return 1
    local original_uuid intent_bytes intent_file
    [[ $(kvm_memory_xpath "$vm" 'count(/VM/TEMPLATE/OS) = 1 and count(/VM/TEMPLATE/OS/UUID) = 1 and count(/VM/TEMPLATE/OS/UUID/@* | /VM/TEMPLATE/OS/UUID/*) = 0') == true ]] || return 1
    original_uuid=$(kvm_memory_xpath "$vm" 'string(/VM/TEMPLATE/OS/UUID)') || return 1
    kvm_memory_uuid_valid "$original_uuid" || return 1
    original_uuid=${original_uuid,,}
    intent_file="$dir/intent"
    [[ -f "$intent_file" && ! -L "$intent_file" && -O "$intent_file" &&
       $(stat -c '%a' -- "$dir") == 700 && $(stat -c '%a' -- "$intent_file") == 600 &&
       $(stat -c '%h' -- "$intent_file") == 1 ]] || return 1
    intent_bytes="$generation $original_uuid $attempt $directory_identity"
    [[ $(stat -c '%s' -- "$intent_file") == $(printf '%s\n' "$intent_bytes" | wc -c | tr -d '[:space:]') &&
       $(cat -- "$intent_file") == "$intent_bytes" ]] || return 1
    record="$dir/network-post.receipt"

    case "$operation" in
        COMMIT) kvm_memory_uuid_valid "$expected" || return 1 ;;
        READ) [[ -z "$expected" ]] || return 1 ;;
        *) return 1 ;;
    esac

    # No readback can invent missing original network-post evidence.
    if [[ "$operation" == READ && ! -f "$record" ]]; then
        return 1
    fi
    identity=$(kvm_memory_live_identity "$name" "$mode" "$attempt" "$policy" "$generation") || return 1
    read -r uuid token boot runtime observed_generation <<< "$identity"
    [[ "$token" == "$attempt" && "$observed_generation" == "$generation" ]] || return 1
    [[ "$uuid" == "$original_uuid" && ( -z "$expected" || "$uuid" == "$expected" ) ]] || return 1

    if [[ "$operation" == COMMIT && ! -e "$record" && ! -L "$record" ]]; then
        tmp=$(mktemp "$dir/receipt.XXXXXXXX") || return 1
        if ! printf '%s\n' "$identity" > "$tmp" || ! sync "$tmp"; then
            rm -f -- "$tmp"
            return 1
        fi
        # Atomic no-replace publication; never overwrite conflicting evidence.
        ln -T -- "$tmp" "$record" 2>/dev/null || true
        rm -f -- "$tmp" || return 1
    fi

    [[ -f "$record" && ! -L "$record" && -O "$record" &&
       $(stat -c '%a' -- "$record") == 600 && $(stat -c '%h' -- "$record") == 1 ]] || return 1
    size=$(stat -c '%s' -- "$record") || return 1
    [[ "$size" =~ ^[0-9]{1,3}$ ]] && (( size > 0 && size <= 320 )) || return 1
    [[ "$size" == "$(printf '%s\n' "$identity" | wc -c | tr -d '[:space:]')" ]] || return 1
    saved=$(cat -- "$record") || return 1
    [[ "$saved" == "$identity" ]] || return 1
    if [[ "$operation" == COMMIT ]]; then
        sync "$record" && sync -f "$dir" || return 1
    fi
    [[ $(stat -c '%d:%i' -- "$parent") == "$directory_identity" &&
       $(kvm_memory_deployment_parent "$vm" "$deployment") == "$parent" &&
       $(kvm_memory_live_identity "$name" "$mode" "$attempt" "$policy" "$generation") == "$identity" ]] || return 1
    printf '%s %s LS_NATIVE_LAUNCH_VERIFIED %s\n' "$generation" "$uuid" "$attempt"
}
