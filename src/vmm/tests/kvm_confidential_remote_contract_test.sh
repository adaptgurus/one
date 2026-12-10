#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Source fixture: only synthetic local remotes; no real VM/host effects.
set -e
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
fixture="$(mktemp -d)"
trap 'rm -rf -- "$fixture"' EXIT
base="$fixture/vmm/kvm"
mkdir -p "$base" "$fixture/etc/vmm/kvm"
cp "$ROOT/vmm_mad/remotes/kvm/ccv1_lifecycle" "$base/"
printf 'export LIBVIRT_URI=qemu:///system\n' > "$fixture/etc/vmm/kvm/kvmrc"
printf '%s\n' '# LAYERSENTRY_CCV1_REMOTE_CONTRACT=2' > "$fixture/scripts_common.sh"
for action in deploy shutdown cancel launch_receipt memory_encryption_guard.sh; do
    cat > "$base/$action" <<'FIXTURE'
#!/bin/bash
# LAYERSENTRY_CCV1_REMOTE_CONTRACT=2
[ "$LAYERSENTRY_CCV1_REMOTE_CHECKED" = "2" ] || exit 1
printf 'FIXTURE_EFFECT\n'
FIXTURE
    chmod +x "$base/$action"
done
ticket=ONE_DRS_REQUEST=$(printf '%064d' 1)
hashes=()
for file in "$base/ccv1_lifecycle" "$base/deploy" "$base/shutdown" "$base/cancel" "$fixture/scripts_common.sh" "$base/launch_receipt" "$base/memory_encryption_guard.sh"; do
    hash="$(sha256sum "$file")"
    hashes+=("${hash%% *}")
done
[ "$("$base/ccv1_lifecycle" check deploy "${hashes[@]}")" = CCV1_REMOTE_READY ]
[ "$("$base/ccv1_lifecycle" execute deploy "${hashes[@]}" fixture-deployment fixture-host 12 fixture-host "$ticket" DEPLOY)" = FIXTURE_EFFECT ]
[ "$("$base/ccv1_lifecycle" execute cancel "${hashes[@]}" 11111111-2222-4333-8444-555555555555 fixture-host CCV1 one-12 12 fixture-host "$ticket" CANCEL)" = FIXTURE_EFFECT ]
for ticket_case in MISSING MALFORMED MISMATCH; do
    real_ticket=("$ticket" DEPLOY)
    case "$ticket_case" in
        MISSING) real_ticket=() ;;
        MALFORMED) real_ticket=("ONE_DRS_REQUEST=invalid" DEPLOY) ;;
        MISMATCH) real_ticket=("$ticket" SHUTDOWN) ;;
    esac
    if "$base/ccv1_lifecycle" execute deploy "${hashes[@]}" fixture-deployment fixture-host 12 fixture-host "${real_ticket[@]}"; then exit 1; fi
done
if "$base/ccv1_lifecycle" execute cancel "${hashes[@]}" 11111111-2222-4333-8444-555555555555 fixture-host CCV1 one-13 12 fixture-host "$ticket" CANCEL; then
    echo "Unexpected protected remote admission" >&2
    exit 1
fi
[ "$("$base/ccv1_lifecycle" execute launch_receipt "${hashes[@]}" /fixture/deployment READ aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee '')" = FIXTURE_EFFECT ]
if "$base/ccv1_lifecycle" execute launch_receipt "${hashes[@]}" /fixture/deployment READ aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee supplied-result; then
    echo "Unexpected observation input authority" >&2
    exit 1
fi
printf 'export LIBVIRT_URI=qemu:///session\n' > "$fixture/etc/vmm/kvm/kvmrc"
if "$base/ccv1_lifecycle" check deploy "${hashes[@]}"; then
    echo "Unexpected protected remote admission" >&2
    exit 1
fi
printf 'export LIBVIRT_URI=qemu:///system\n' > "$fixture/etc/vmm/kvm/kvmrc"
printf '\n# changed original remote\n' >> "$base/deploy"
if "$base/ccv1_lifecycle" check deploy "${hashes[@]}"; then
    echo "Unexpected protected remote admission" >&2
    exit 1
fi
if "$base/ccv1_lifecycle" execute deploy "${hashes[@]}" fixture-deployment fixture-host 12 fixture-host "$ticket" DEPLOY; then
    echo "Unexpected protected remote admission" >&2
    exit 1
fi
