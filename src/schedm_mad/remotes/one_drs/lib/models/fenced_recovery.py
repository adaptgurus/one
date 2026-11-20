from dataclasses import dataclass, field
from typing import Optional


@dataclass
class FencedRecovery:
    """Already verified native facts; never fetch or mint authority in Python."""

    class Meta:
        name = "ONE_DRS_FENCED_RECOVERY"

    source: list["FencedRecovery.Source"] = field(
        default_factory=list, metadata={"name": "SOURCE", "type": "Element"}
    )

    @dataclass
    class Source:
        host_id: Optional[int] = field(
            default=None, metadata={"name": "HOST_ID", "type": "Element", "required": True}
        )
        claim_sha256: Optional[str] = field(
            default=None, metadata={"name": "CLAIM_SHA256", "type": "Element", "required": True}
        )
        envelope: Optional[str] = field(
            default=None, metadata={"name": "ENVELOPE", "type": "Element", "required": True}
        )
        vm_ids: Optional["FencedRecovery.Source.VmIds"] = field(
            default=None, metadata={"name": "VM_IDS", "type": "Element", "required": True}
        )

        @dataclass
        class VmIds:
            id: list[int] = field(default_factory=list, metadata={"name": "ID", "type": "Element"})
