"""Native scheduler-owned reserve identity; no UI or caller may construct authority."""
from dataclasses import dataclass, field
from typing import Optional


@dataclass
class AdmissionInput:
    nonce: str = field(metadata={"name": "NONCE", "type": "Element", "required": True})
    epoch: str = field(metadata={"name": "EPOCH", "type": "Element", "required": True})
    input_sha256: str = field(metadata={"name": "INPUT_SHA256", "type": "Element", "required": True})
    instance: str = field(metadata={"name": "INSTANCE", "type": "Element", "required": True})
    mode: str = field(metadata={"name": "MODE", "type": "Element", "required": True})
    resource_id: int = field(metadata={"name": "RESOURCE_ID", "type": "Element", "required": True})


@dataclass
class AdmissionProof:
    input: AdmissionInput = field(metadata={"name": "INPUT", "type": "Element", "required": True})
    protection: str = field(metadata={"name": "PROTECTION", "type": "Element", "required": True})
    outcome_sha256: str = field(metadata={"name": "OUTCOME_SHA256", "type": "Element", "required": True})
    steps: int = field(metadata={"name": "STEPS", "type": "Element", "required": True})
    automation_qualification_sha256: Optional[str] = field(
        default=None, metadata={"name": "AUTOMATION_QUALIFICATION_SHA256", "type": "Element"},
    )
