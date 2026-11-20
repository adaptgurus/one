from dataclasses import dataclass, field
from typing import Optional
from lib.models.admission import AdmissionProof


@dataclass
class Plan:
    class Meta:
        name = "PLAN"

    id: Optional[int] = field(
        default=None,
        metadata={
            "name": "ID",
            "type": "Element",
            "required": True,
        },
    )
    template_sha256: Optional[str] = field(
        default=None,
        metadata={"name": "TEMPLATE_SHA256", "type": "Element"},
    )
    request_nonce: Optional[str] = field(
        default=None, metadata={"name": "REQUEST_NONCE", "type": "Element"},
    )
    request_error: Optional[str] = field(
        default=None, metadata={"name": "REQUEST_ERROR", "type": "Element"},
    )
    admission_proof: Optional[AdmissionProof] = field(
        default=None, metadata={"name": "ADMISSION_PROOF", "type": "Element"},
    )
    action: list["Plan.Action"] = field(
        default_factory=list,
        metadata={
            "name": "ACTION",
            "type": "Element",
            "min_occurs": 1,
        },
    )

    @dataclass
    class Action:
        vm_id: Optional[int] = field(
            default=None,
            metadata={
                "name": "VM_ID",
                "type": "Element",
                "required": True,
            },
        )
        operation: Optional[str] = field(
            default=None,
            metadata={
                "name": "OPERATION",
                "type": "Element",
                "required": True,
            },
        )
        host_id: Optional[int] = field(
            default=None,
            metadata={
                "name": "HOST_ID",
                "type": "Element",
            },
        )
        ds_id: Optional[int] = field(
            default=None,
            metadata={
                "name": "DS_ID",
                "type": "Element",
            },
        )
        eligibility_sha256: Optional[str] = field(
            default=None,
            metadata={"name": "ELIGIBILITY_SHA256", "type": "Element"},
        )
        nic: list["Plan.Action.Nic"] = field(
            default_factory=list,
            metadata={
                "name": "NIC",
                "type": "Element",
            },
        )

        @dataclass
        class Nic:
            nic_id: Optional[int] = field(
                default=None,
                metadata={
                    "name": "NIC_ID",
                    "type": "Element",
                    "required": True,
                },
            )
            network_id: Optional[int] = field(
                default=None,
                metadata={
                    "name": "NETWORK_ID",
                    "type": "Element",
                    "required": True,
                },
            )
