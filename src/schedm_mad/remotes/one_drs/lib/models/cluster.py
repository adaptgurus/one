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
    one_drs_production_capabilities: Optional["Cluster.OneDrsProductionCapabilities"] = field(
        default=None,
        metadata={"name": "ONE_DRS_PRODUCTION_CAPABILITIES", "type": "Element"},
    )
    one_drs_compliance_capabilities: Optional["Cluster.OneDrsComplianceCapabilities"] = field(
        default=None,
        metadata={"name": "ONE_DRS_COMPLIANCE_CAPABILITIES", "type": "Element"},
    )
    one_drs_optimization_quality_capabilities: Optional["Cluster.OneDrsOptimizationQualityCapabilities"] = field(
        default=None,
        metadata={"name": "ONE_DRS_OPTIMIZATION_QUALITY_CAPABILITIES", "type": "Element"},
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
    class OneDrsProductionCapabilities:
        version: Optional[int] = field(default=None, metadata={"name": "VERSION", "type": "Element"})
        selector: Optional[str] = field(default=None, metadata={"name": "SELECTOR", "type": "Element"})
        accounting: Optional[str] = field(default=None, metadata={"name": "ACCOUNTING", "type": "Element"})
        recovery: Optional[str] = field(default=None, metadata={"name": "RECOVERY", "type": "Element"})
        cascade: Optional[str] = field(default=None, metadata={"name": "CASCADE", "type": "Element"})
        fencing: Optional[str] = field(default=None, metadata={"name": "FENCING", "type": "Element"})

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
    class OneDrsOptimizationQualityCapabilities:
        # Descriptive native capability only; this does not authorize automation.
        version: Optional[int] = field(default=None, metadata={"name": "VERSION", "type": "Element"})
        benefit_gate: Optional[str] = field(default=None, metadata={"name": "BENEFIT_GATE", "type": "Element"})
        balance_units: Optional[str] = field(default=None, metadata={"name": "BALANCE_UNITS", "type": "Element"})
        pack_units: Optional[str] = field(default=None, metadata={"name": "PACK_UNITS", "type": "Element"})
        repair: Optional[str] = field(default=None, metadata={"name": "REPAIR", "type": "Element"})
        production_qualification: Optional[str] = field(default=None, metadata={"name": "PRODUCTION_QUALIFICATION", "type": "Element"})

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
        runtime_manifest_sha256: Optional[str] = field(default=None, metadata={"name": "RUNTIME_MANIFEST_SHA256", "type": "Element"})
        config_sha256: Optional[str] = field(default=None, metadata={"name": "CONFIG_SHA256", "type": "Element"})
        policy_sha256: Optional[str] = field(default=None, metadata={"name": "POLICY_SHA256", "type": "Element"})
        issued_unix_seconds: Optional[int] = field(default=None, metadata={"name": "ISSUED_UNIX_SECONDS", "type": "Element"})
        expires_unix_seconds: Optional[int] = field(default=None, metadata={"name": "EXPIRES_UNIX_SECONDS", "type": "Element"})

        def __post_init__(self):
            # Preserve observed status only. This structural check does not
            # authorize automation, verify signatures or qualify physical HA.
            hashes = (self.runtime_manifest_sha256, self.config_sha256, self.policy_sha256)
            times = (self.issued_unix_seconds, self.expires_unix_seconds)
            if self.version == 1:
                if any(value is not None for value in hashes + times):
                    raise ValueError("Native v1 qualification cannot carry v2 runtime fields")
                return
            if self.version != 2:
                raise ValueError("Unsupported native automation qualification version")
            if any(type(value) is not int or not 0 <= value <= 253402300799 for value in times):
                raise ValueError("Native v2 qualification validity fields are unavailable or invalid")
            if self.state == "QUALIFIED":
                if any(not isinstance(value, str) or len(value) != 64 or
                       any(char not in "0123456789abcdef" for char in value) for value in hashes):
                    raise ValueError("Native v2 qualified runtime digests are unavailable or invalid")
                if not 0 < self.issued_unix_seconds < self.expires_unix_seconds:
                    raise ValueError("Native v2 qualification validity interval is invalid")
            elif self.state == "DISABLED":
                if any(value not in (None, "") for value in hashes) or times != (0, 0):
                    raise ValueError("Native v2 disabled status cannot carry active runtime authority")
                # xsdata represents an explicit empty string element as None.
                # Preserve the native v2 empty suffix when serializing it again.
                self.runtime_manifest_sha256 = self.config_sha256 = self.policy_sha256 = ""
            else:
                raise ValueError("Unsupported native v2 automation qualification state")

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

