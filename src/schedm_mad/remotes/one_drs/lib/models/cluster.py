from dataclasses import dataclass, field
from typing import Optional


@dataclass
class Cluster:
    class Meta:
        name = "CLUSTER"

    id: Optional[int] = field(
        default=None,
        metadata={
            "name": "ID",
            "type": "Element",
            "required": True,
        },
    )
    name: Optional[str] = field(
        default=None,
        metadata={
            "name": "NAME",
            "type": "Element",
            "required": True,
        },
    )
    hosts: Optional["Cluster.Hosts"] = field(
        default=None,
        metadata={
            "name": "HOSTS",
            "type": "Element",
            "required": True,
        },
    )
    datastores: Optional["Cluster.Datastores"] = field(
        default=None,
        metadata={
            "name": "DATASTORES",
            "type": "Element",
            "required": True,
        },
    )
    vnets: Optional["Cluster.Vnets"] = field(
        default=None,
        metadata={
            "name": "VNETS",
            "type": "Element",
            "required": True,
        },
    )
    template: Optional[object] = field(
        default=None,
        metadata={
            "name": "TEMPLATE",
            "type": "Element",
        },
    )
    template_sha256: Optional[str] = field(
        default=None,
        metadata={"name": "TEMPLATE_SHA256", "type": "Element"},
    )
    one_drs_checked_capabilities: Optional["Cluster.OneDrsCheckedCapabilities"] = field(
        default=None,
        metadata={"name": "ONE_DRS_CHECKED_CAPABILITIES", "type": "Element"},
    )
    one_drs_fenced_recovery_capabilities: Optional["Cluster.OneDrsFencedRecoveryCapabilities"] = field(
        default=None,
        metadata={"name": "ONE_DRS_FENCED_RECOVERY_CAPABILITIES", "type": "Element"},
    )
    one_drs_compliance_capabilities: Optional["Cluster.OneDrsComplianceCapabilities"] = field(
        default=None,
        metadata={"name": "ONE_DRS_COMPLIANCE_CAPABILITIES", "type": "Element"},
    )
    one_drs_automation_qualification: Optional["Cluster.OneDrsAutomationQualification"] = field(
        default=None,
        metadata={"name": "ONE_DRS_AUTOMATION_QUALIFICATION", "type": "Element"},
    )
    one_drs_plan_eligibility: Optional["Cluster.OneDrsPlanEligibility"] = field(
        default=None, metadata={"name": "ONE_DRS_PLAN_ELIGIBILITY", "type": "Element"},
    )
    plan_sha256: Optional[str] = field(
        default=None,
        metadata={"name": "PLAN_SHA256", "type": "Element"},
    )
    plan: Optional["Cluster.Plan"] = field(
        default=None,
        metadata={
            "name": "PLAN",
            "type": "Element",
        },
    )

    @dataclass
    class OneDrsCheckedCapabilities:
        version: Optional[int] = field(default=None, metadata={"name": "VERSION", "type": "Element"})
        migration: Optional[str] = field(default=None, metadata={"name": "MIGRATION", "type": "Element"})
        capacity: Optional[str] = field(default=None, metadata={"name": "CAPACITY", "type": "Element"})
        recovery: Optional[str] = field(default=None, metadata={"name": "RECOVERY", "type": "Element"})
        eligibility: Optional[str] = field(default=None, metadata={"name": "ELIGIBILITY", "type": "Element"})
        generate: Optional[str] = field(default=None, metadata={"name": "GENERATE", "type": "Element"})
        reject: Optional[str] = field(default=None, metadata={"name": "REJECT", "type": "Element"})
        vmgroup: Optional[str] = field(default=None, metadata={"name": "VMGROUP", "type": "Element"})
        reserve: Optional[str] = field(default=None, metadata={"name": "RESERVE", "type": "Element"})
        driver_correlation: Optional[str] = field(default=None, metadata={"name": "DRIVER_CORRELATION", "type": "Element"})
        fencing: Optional[str] = field(default=None, metadata={"name": "FENCING", "type": "Element"})
        automation: Optional[str] = field(default=None, metadata={"name": "AUTOMATION", "type": "Element"})

    @dataclass
    class OneDrsFencedRecoveryCapabilities:
        version: Optional[int] = field(default=None, metadata={"name": "VERSION", "type": "Element"})
        security_state: Optional[str] = field(default=None, metadata={"name": "SECURITY_STATE", "type": "Element"})
        durable_security_state_recovery: Optional[str] = field(default=None, metadata={"name": "DURABLE_SECURITY_STATE_RECOVERY", "type": "Element"})

    @dataclass
    class OneDrsComplianceCapabilities:
        version: Optional[int] = field(default=None, metadata={"name": "VERSION", "type": "Element"})
        scope: Optional[str] = field(default=None, metadata={"name": "SCOPE", "type": "Element"})
        healing: Optional[str] = field(default=None, metadata={"name": "HEALING", "type": "Element"})

    @dataclass
    class OneDrsAutomationQualification:
        version: Optional[int] = field(default=None, metadata={"name": "VERSION", "type": "Element"})
        state: Optional[str] = field(default=None, metadata={"name": "STATE", "type": "Element"})
        binary_sha256: Optional[str] = field(default=None, metadata={"name": "BINARY_SHA256", "type": "Element"})
        qualification_sha256: Optional[str] = field(default=None, metadata={"name": "QUALIFICATION_SHA256", "type": "Element"})
        evidence_sha256: Optional[str] = field(default=None, metadata={"name": "EVIDENCE_SHA256", "type": "Element"})
        modes: Optional[str] = field(default=None, metadata={"name": "MODES", "type": "Element"})
        reason: Optional[str] = field(default=None, metadata={"name": "REASON", "type": "Element"})
        physical_qualification: Optional[str] = field(default=None, metadata={"name": "PHYSICAL_QUALIFICATION", "type": "Element"})

    @dataclass
    class OneDrsPlanEligibility:
        state: Optional[str] = field(default=None, metadata={"name": "STATE", "type": "Element"})
        reason: Optional[str] = field(default=None, metadata={"name": "REASON", "type": "Element"})
        scope: Optional[str] = field(default=None, metadata={"name": "SCOPE", "type": "Element"})

    @dataclass
    class Hosts:
        id: list[int] = field(
            default_factory=list,
            metadata={
                "name": "ID",
                "type": "Element",
            },
        )

    @dataclass
    class Datastores:
        id: list[int] = field(
            default_factory=list,
            metadata={
                "name": "ID",
                "type": "Element",
            },
        )

    @dataclass
    class Vnets:
        id: list[int] = field(
            default_factory=list,
            metadata={
                "name": "ID",
                "type": "Element",
            },
        )

    @dataclass
    class Plan:
        id: Optional[int] = field(
            default=None,
            metadata={
                "name": "ID",
                "type": "Element",
                "required": True,
            },
        )
        state: Optional[int] = field(
            default=None,
            metadata={
                "name": "STATE",
                "type": "Element",
                "required": True,
            },
        )
        checked_execution: Optional[int] = field(
            default=None,
            metadata={"name": "CHECKED_EXECUTION", "type": "Element"},
        )
        generation: Optional[str] = field(
            default=None,
            metadata={"name": "GENERATION", "type": "Element"},
        )
        template_sha256: Optional[str] = field(
            default=None,
            metadata={"name": "TEMPLATE_SHA256", "type": "Element"},
        )
        request: Optional["Cluster.Plan.Request"] = field(default=None, metadata={"name": "REQUEST", "type": "Element"})

        action: Optional["Cluster.Plan.Action"] = field(
            default=None,
            metadata={
                "name": "ACTION",
                "type": "Element",
                "required": True,
            },
        )

        @dataclass
        class Request:
            nonce: Optional[str] = field(default=None, metadata={"name": "NONCE", "type": "Element"})
            action: Optional[str] = field(default=None, metadata={"name": "ACTION", "type": "Element"})
            state: Optional[str] = field(default=None, metadata={"name": "STATE", "type": "Element"})
            template_sha256: Optional[str] = field(default=None, metadata={"name": "TEMPLATE_SHA256", "type": "Element"})
            base_plan_sha256: Optional[str] = field(default=None, metadata={"name": "BASE_PLAN_SHA256", "type": "Element"})
            plan_generation: Optional[str] = field(default=None, metadata={"name": "PLAN_GENERATION", "type": "Element"})
            error: Optional[str] = field(default=None, metadata={"name": "ERROR", "type": "Element"})
            instance: Optional[str] = field(default=None, metadata={"name": "INSTANCE", "type": "Element"})
            started_at: Optional[int] = field(default=None, metadata={"name": "STARTED_AT", "type": "Element"})

        @dataclass
        class Action:
            id: Optional[int] = field(
                default=None,
                metadata={
                    "name": "ID",
                    "type": "Element",
                    "required": True,
                },
            )
            vm_id: Optional[int] = field(
                default=None,
                metadata={
                    "name": "VM_ID",
                    "type": "Element",
                    "required": True,
                },
            )
            state: Optional[int] = field(
                default=None,
                metadata={
                    "name": "STATE",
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
                    "required": True,
                },
            )
            eligibility_sha256: Optional[str] = field(
                default=None, metadata={"name": "ELIGIBILITY_SHA256", "type": "Element"},
            )
            ds_id: Optional[int] = field(
                default=None,
                metadata={
                    "name": "DS_ID",
                    "type": "Element",
                    "required": True,
                },
            )
            timestamp: Optional[int] = field(
                default=None,
                metadata={
                    "name": "TIMESTAMP",
                    "type": "Element",
                    "required": True,
                },
            )
