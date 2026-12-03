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

    encryption=$(kvm_memory_xpath "$xml" 'count(/VM/TEMPLATE/MEMORY_ENCRYPTION)') || return 1
    case "$encryption" in
        0) encryption=NONE ;;
        1)
            [[ $(kvm_memory_xpath "$xml" 'count(/VM/TEMPLATE/MEMORY_ENCRYPTION/TYPE) = 1 and count(/VM/TEMPLATE/MEMORY_ENCRYPTION/TYPE/*) = 0 and count(/VM/TEMPLATE/MEMORY_ENCRYPTION/text()[normalize-space(.)!=""]) = 0') == true ]] || return 1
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
    if [[ "$mode" == NONE ]]; then
        [[ "$count" == 0 ]]
        return
    fi
    [[ "$count" == 1 && $(kvm_memory_xpath "$xml" 'count(/VM/TEMPLATE/LS_NATIVE_LAUNCH_ATTEMPT/*)') == 0 ]] || return 1
    value=$(kvm_memory_xpath "$xml" 'string(/VM/TEMPLATE/LS_NATIVE_LAUNCH_ATTEMPT)') || return 1
    kvm_memory_uuid_valid "$value" || return 1
    printf '%s' "$value"
}

kvm_memory_uuid_valid()
{
    [[ "$1" =~ ^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$ ]]
}

kvm_memory_domain_matches()
{
    local xml=$1 name=$2 mode=$3 uuid=$4 attempt=${5:-} policy expected actual_uuid uuid_count
    local metadata_path='/domain/metadata/*[local-name()="vm" and namespace-uri()="http://opennebula.org/xmlns/libvirt/1.0"]/*[local-name()="launch_attempt" and namespace-uri()="http://opennebula.org/xmlns/libvirt/1.0"]'
    if [[ -n "$attempt" ]]; then
        kvm_memory_uuid_valid "$attempt" || return 1
        [[ $(kvm_memory_xpath "$xml" "count($metadata_path)") == 1 &&
           $(kvm_memory_xpath "$xml" "count($metadata_path/*)") == 0 &&
           $(kvm_memory_xpath "$xml" "string($metadata_path)") == "$attempt" ]] || return 1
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
        SEV) expected=3 ;;
        SEV-ES) expected=7 ;;
        *) return 1 ;;
    esac

    [[ $(kvm_memory_xpath "$xml" 'count(//*[local-name()="launchSecurity"]) = 1 and count(/domain/launchSecurity) = 1 and /domain/launchSecurity/@type = "sev" and count(/domain/launchSecurity/policy) = 1 and count(/domain/launchSecurity/policy/*) = 0') == true ]] || return 1
    policy=$(kvm_memory_xpath "$xml" 'normalize-space(/domain/launchSecurity/policy)') || return 1

    # libvirt may canonicalize leading zeroes in the hexadecimal policy.
    if [[ "$policy" =~ ^0[xX][0-9a-fA-F]{1,8}$ ]]; then
        [[ $(printf '%d' "$policy") == "$expected" ]]
    else
        [[ "$policy" == "$expected" ]]
    fi
}

# A protected launch remains paused until the exact domain UUID/name, policy
# and paused state are observed. No blind destroy or retry on ambiguity.
kvm_memory_create()
{
    local deployment=$1 name=$2 mode=$3 expected_uuid=$4 attempt=${5:-} uuid observed state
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
        if [[ "$state" != paused ]] || ! kvm_memory_domain_matches "$observed" "$name" "$mode" "$uuid" "$attempt"; then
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
        if [[ "$state" != running ]] || ! kvm_memory_domain_matches "$observed" "$name" "$mode" "$uuid" "$attempt"; then
            error_message "NATIVE_LAUNCH_OUTCOME_UNKNOWN: post-resume launch verification mismatch."
            return 1
        fi
    fi
    printf '%s\n' "$uuid"
}
