#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# XML fixture only; no libvirt calls or guest effects.
set -e
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
source "$ROOT/mad/sh/scripts_common.sh"
plain='<domain type="kvm"><name>one-1</name></domain>'
sev='<domain type="kvm"><launchSecurity type="sev"><policy>0x0003</policy></launchSecurity></domain>'
es='<domain type="kvm"><launchSecurity type="sev"><cbitpos>47</cbitpos><reducedPhysBits>1</reducedPhysBits><policy>0x0007</policy></launchSecurity></domain>'
kvm_verify_launch_policy "$plain" "" no
kvm_verify_launch_policy "$sev" 3 no
kvm_verify_launch_policy "$es" 7 no
! kvm_verify_launch_policy "$sev" "" no
! kvm_verify_launch_policy "$plain" 3 no
! kvm_verify_launch_policy "$sev" 7 no
! kvm_verify_launch_policy '<domain><LaunchSecurity type="sev"/></domain>' "" no
! kvm_verify_launch_policy '<domain><launchSecurity type="sev"><policy>0x3</policy><policy>0x3</policy></launchSecurity></domain>' 3 no
! kvm_verify_launch_policy '<domain><launchSecurity type="sev"><policy>0x3</policy><session>unknown</session></launchSecurity></domain>' 3 no
! kvm_verify_launch_policy '<domain><launchSecurity type="sev"><policy>0x3</policy></launchSecurity><devices><graphics type="vnc"/></devices></domain>' 3 no
