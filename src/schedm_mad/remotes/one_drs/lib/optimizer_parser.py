#!/usr/bin/env python3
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
# -------------------------------------------------------------------------- #

from collections import defaultdict
import io
import json
import hashlib
import math
import platform
import sys
import time
from dataclasses import replace
from typing import Any

import yaml
from pulp import COIN_CMD, COINMP_DLL, GLPK_CMD
from xsdata.formats.dataclass.parsers import XmlParser

from lib.mapper.ilp_optimizer import ILPOptimizer
from lib.confidential_placement import (
    STANDARD, UNKNOWN, PROFILES, OVERHEAD_MIB, HostEncryptionCapacity,
    native_placement_inventory, validate_solution,
)
from lib.mapper.benefit import FIELDS as BENEFIT_FIELDS, parse_policy as parse_benefit_policy
from lib.benefit_inputs import observe as observe_benefit_inputs
from lib.mapper.model import (
    Allocation,
    Capacity,
    DStoreCapacity,
    DStoreRequirement,
    HostCapacity,
    PCIDevice,
    PCIDeviceRequirement,
    VMGroup,
    VMRequirements,
    VMState,
    VNetCapacity,
)
from lib.models.scheduler_driver_action import SchedulerDriverAction
from lib.resilience import (
    ResiliencePolicy,
    migration_cooldown_holds,
    validate_resilience,
)


class MissingPlacementObservations(ValueError):
    """A PLACE request lacks capacity observations required for scheduling."""


class OptimizerParser:
    CONFIG_FILE_PATH = "/etc/one/schedulers/one_drs.conf"
    SOLVERS = {"GLPK": GLPK_CMD, "CBC": COIN_CMD, "COINMP": COINMP_DLL}
    # pulp ships the CBC solver under a per-architecture folder; map the
    # Linux uname -m value to pulp's folder name
    ARCH_MAP = {"x86_64": "i64", "aarch64": "arm64"}
    DATASTORE_TYPE = {
        # Standard datastore for disk images.
        0: "IMAGE_DS",
        # System datastore for disks of running VMs.
        1: "SYSTEM_DS",
        # File datastore for context, kernel, initrd files.
        2: "FILE_DS",
        # Backup datastore for VMs.
        3: "BACKUP_DS"
    }
    DEFAULT_CONFIG = {
        "DEFAULT_SCHED": {
            "SOLVER": "CBC",
            "SOLVER_PATH": "/usr/lib/one/python/pulp/solverdir/cbc/linux/$arch/cbc",
        },
        "PLACE": {
            "POLICY": "BALANCE",
            "WEIGHTS": {
                "CPU": 1
            },
        },
        "OPTIMIZE": {
            "POLICY": "BALANCE",
            "MIGRATION_THRESHOLD": -1,
            "HOST_MIGRATION_THRESHOLD": -1,
            "DS_MIGRATION_THRESHOLD": 0,
            "MIGRATION_COOLDOWN_SECONDS": 0,
            "BENEFIT_GATE_ENABLED": "NO",
            "WEIGHTS": {
                "CPU_USAGE": 1,
            },
        },
        "PREDICTIVE": 0,
        "MEMORY_SYSTEM_DS_SCALE": 0,
        "DIFFERENT_VNETS": True,
        "RESILIENCE": {
            "ENABLED": False,
            "HOST_FAILURE_TOLERANCE": 0,
            "FAILURE_DOMAIN_TOLERANCE": 0,
            "CPU_RESERVE_PERCENT": 0,
            "MEMORY_RESERVE_PERCENT": 0,
            "MIN_HEALTHY_HOSTS": 1,
            "FAILURE_DOMAIN_SPREAD": False,
            "REQUIRE_FAILURE_DOMAIN_LABELS": False,
            "COMBINED_FAILURE_MODES": False,
            "MAX_GROUP_MIGRATIONS": -1,
            "MAX_FAILURE_SCENARIOS": 1024,
        },
    }

    __slots__ = (
        "_decision_evidence",
        "_quality_trace",
        "_original_input",
        "_automation_context",
        "_solver_guard",
        "_solver_optimizer",
        "_solver_proof",
        "_checked_request",
        "_reserve_input",
        "_reserve_state",
        "parser",
        "scheduler_driver_action",
        "config",
        "mode",
        "_plan_id",
        "_system_local_dstore_hosts",
        "_system_local_dstore_attrs",
        "_system_shared_dstore_attrs",
        "_image_dstore_attrs",
        "_curr_alloc",
        "_used_local_dstores",
        "_used_shared_dstores",
        "_confidential_profiles",
        "_confidential_capacity",
        "_confidential_restricted",
        "_confidential_requirements",
    )

    def __init__(self, stdin_data: bytes, mode: str, decision_evidence=None):
        self._decision_evidence = decision_evidence
        self._quality_trace = {}
        from native_automation_context import parse_context
        context = parse_context(stdin_data)
        self._original_input = stdin_data
        (
            self._confidential_profiles,
            self._confidential_capacity,
            self._confidential_restricted,
        ) = native_placement_inventory(stdin_data, int(time.time()))
        self._confidential_requirements = None
        self._automation_context = (json.dumps(context, sort_keys=True, separators=(",", ":")).encode()
                                    if context is not None else None)
        self._solver_guard = self._solver_optimizer = self._solver_proof = None
        from lib.checked_request import request_binding
        from lib.reserve_input import reserve_input
        self._reserve_input = reserve_input(stdin_data, mode)
        if context is not None and (mode.upper() != "OPTIMIZE" or self._reserve_input is None):
            raise ValueError("Native production automation requires its original OPTIMIZE admission input")
        self._reserve_state = None
        self._checked_request = request_binding(stdin_data)
        if self._checked_request is not None and mode.lower() != "optimize":
            raise ValueError("Checked request is only valid for native optimization")
        self.parser = XmlParser()
        self.parser.config.fail_on_unknown_properties = False
        self.scheduler_driver_action: SchedulerDriverAction = self.parser.parse(
            io.BytesIO(stdin_data), SchedulerDriverAction
        )
        self.config = (self._load_config(mode) if decision_evidence is None
                       else self._load_config(mode, decision_evidence))
        self.mode = mode
        self._plan_id = -1

        # The required attributes of the datastores.
        # Dict {dstore id: dstore attrs} for system local datastores.
        local_dstore_attrs: dict[int, dict[str, Any]] = {}
        # Dict {dstore id: dstore attrs} for system shared datastores.
        shared_dstore_attrs: dict[int, dict[str, Any]] = {}
        # Dict {dstore id: dstore attrs} for image datastores.
        image_dstore_attrs: dict[int, dict[str, Any]] = {}
        seen_dstore_ids = set()
        for data in self.scheduler_driver_action.datastore_pool.datastore:
            if type(data.id) is not int or data.id < 0 or data.id in seen_dstore_ids:
                raise ValueError("Invalid or duplicate native datastore identity")
            seen_dstore_ids.add(data.id)
            type_ = self.DATASTORE_TYPE[data.type_value]
            tm_mad = data.tm_mad.upper()
            attrs: dict[str, Any] = {"TYPE": type_, "TM_MAD": tm_mad}
            seen_storage_fields = set()
            for item in data.template.children:
                key = item.qname.upper()
                if key in {"SHARED", "LIMIT_MB", "DS_MIGRATE"}:
                    if (key in seen_storage_fields or getattr(item, "children", None)
                            or getattr(item, "attributes", None)):
                        raise ValueError("Ambiguous native datastore capacity policy")
                    seen_storage_fields.add(key)
                if key == "SHARED":
                    attrs["SHARED"] = item.text.upper()
                elif item.qname.upper() == "LIMIT_MB":
                    attrs["LIMIT_MB"] = int(item.text.upper())
                elif item.qname.upper() == "DS_MIGRATE":
                    attrs["DS_MIGRATE"] = item.text.upper() == "YES"
            if type_ == "SYSTEM_DS":
                attrs["CLUSTERS"] = list(data.clusters.id)
                if (shared := attrs.get("SHARED")) == "YES":
                    attrs["TOTAL_MB"] = data.total_mb
                    attrs["USED_MB"] = data.used_mb
                    shared_dstore_attrs[data.id] = attrs
                elif shared == "NO":
                    local_dstore_attrs[data.id] = attrs
            elif type_ == "IMAGE_DS":
                attrs["TOTAL_MB"] = data.total_mb
                attrs["USED_MB"] = data.used_mb
                attrs["CLUSTERS"] = data.clusters.id
                image_dstore_attrs[data.id] = attrs
        self._system_local_dstore_attrs = local_dstore_attrs
        self._system_shared_dstore_attrs = shared_dstore_attrs
        self._image_dstore_attrs = image_dstore_attrs

        # The hosts assiciated to the system local datastores.
        # Dict {dstore id: host ids} for system local datastores.
        local_dstore_hosts: defaultdict[int, set[int]] = defaultdict(set)
        host_cluster_ids: dict[int, int] = {}
        for host_data in self.scheduler_driver_action.host_pool.host:
            host_id = int(host_data.id)
            host_cluster_ids[host_id] = int(host_data.cluster_id)
            for dstore_data in host_data.host_share.datastores.ds:
                if dstore_data.id in local_dstore_attrs:
                    local_dstore_hosts[dstore_data.id].add(host_id)
        self._system_local_dstore_hosts = self._expand_local_dstore_hosts(
            local_dstore_hosts,
            local_dstore_attrs,
            host_cluster_ids,
        )

        # Currently used hosts and datastores.
        curr_alloc: dict[int, int] = {}
        used_local_dstores: dict[int, int] = {}
        used_shared_dstores: dict[int, int] = {}
        for data in self.scheduler_driver_action.vm_pool.vm:
            if vm_hist := data.history_records.history:
                vm_id = int(data.id)
                last_rec = max(vm_hist, key=lambda item: int(item.seq))
                if (host_id := last_rec.hid) is not None:
                    curr_alloc[vm_id] = int(host_id)
                if (dstore_id := last_rec.ds_id) is not None:
                    dstore_id_ = int(dstore_id)
                    if dstore_id_ in local_dstore_attrs:
                        used_local_dstores[vm_id] = dstore_id_
                    elif dstore_id_ in shared_dstore_attrs:
                        used_shared_dstores[vm_id] = dstore_id_
        self._curr_alloc = curr_alloc
        self._used_local_dstores = used_local_dstores
        self._used_shared_dstores = used_shared_dstores

    def reserve_proof(self, plan, current_placement, proposed_placement, *, startup_guard=None):
        self.validate_confidential_plan(plan, current_placement, proposed_placement)
        qualification = self._automation_digest(startup_guard)
        if self._reserve_input is None:
            return None
        if self._reserve_state is None:
            raise ValueError("Native reserve input has not been validated")
        from lib.models.admission import AdmissionProof
        from lib.reserve_outcome import validate_outcome, outcome_sha256
        hosts, requirements, policy, groups, background, recovery, degraded = self._reserve_state
        if self._reserve_input.binding.resource_id != plan.id:
            raise ValueError("Native reserve proof resource differs from emitted plan")
        if any(action.vm_id in self._reserve_input.live_pinned_ids for action in plan.action):
            raise ValueError("Serialized action moves an enrolled current-state resident")
        if not policy.enabled:
            # Correlate and consume this native input without claiming a
            # reserve proof. Explicit native NO remains ordinary unprotected
            # scheduling, with native final capacity enforcement unchanged.
            return AdmissionProof(self._reserve_input.binding, "UNPROTECTED", outcome_sha256(plan),
                                  len(plan.action), qualification)
        protection, digest = validate_outcome(
            plan, current_placement, proposed_placement, hosts, requirements, policy, groups,
            background_ids=background, recovery_ids=recovery, degraded_recovery=degraded,
            live_pinned_ids=self._reserve_input.live_pinned_ids,
            stranded=self._reserve_input.stranded,
        )
        return AdmissionProof(self._reserve_input.binding, protection, digest, len(plan.action), qualification)

    def validate_confidential_plan(self, plan, current, proposed):
        requirements = self._confidential_requirements
        if requirements is None:
            raise ValueError("Confidential native requirement projection unavailable")
        capacities = self._confidential_capacity
        # Revalidate freshness at the existing publication boundary when
        # the solver actually selected a protected launch. Ordinary plans
        # never require a positive confidential capability observation.
        if any(
            req.state is VMState.PENDING and req.confidential_profile != STANDARD
            and proposed.get(vid) is not None
            for vid, req in requirements.items()
        ):
            profiles, capacities, restricted = native_placement_inventory(
                self._original_input, int(time.time())
            )
            if profiles != self._confidential_profiles or restricted != self._confidential_restricted:
                raise ValueError("Original confidential scheduler inventory changed")
        validate_solution(requirements, current, proposed, capacities)
        for action in plan.action:
            req = requirements.get(action.vm_id)
            if req is None:
                raise ValueError("Serialized action is outside the original requirement set")
            if req.native_movement_restricted and req.state is not VMState.PENDING:
                raise ValueError("Unqualified protected resident action")
            if req.confidential_profile != STANDARD:
                allocation = proposed.get(req.id)
                if (req.state is not VMState.PENDING or action.operation != "deploy"
                        or allocation is None or action.host_id != allocation.host_id
                        or action.ds_id != allocation.dstore_id):
                    raise ValueError("Serialized protected action differs from admitted placement")

    @property
    def automation_context(self):
        """A fresh view of the exact native context; never template or local defaults."""
        return json.loads(self._automation_context) if self._automation_context is not None else None

    def begin_solver_binding(self, optimizer):
        context = self.automation_context
        if context is None:
            return None
        if self._solver_guard is not None:
            raise ValueError("Native production solver binding was already started")
        from lib.native_solver_binding import capture
        expected = {key: context[key] for key in
                    ("version", "profile", "qualification_sha256", "runtime_manifest_sha256",
                     "config_sha256", "solver")}
        self._solver_guard = capture(expected, self.decision_trace, optimizer._solver,
                                     self.config.get("ORIGINAL_CONFIG_BYTES"), self._reserve_input.binding)
        self._solver_optimizer = optimizer
        return None

    def verify_solver_binding(self, optimizer):
        if self._automation_context is None:
            return None
        if self._solver_guard is None or optimizer is not self._solver_optimizer:
            raise ValueError("Native production solver binding is unavailable or belongs to another optimizer")
        proof = self._solver_guard.verify_unchanged(self.decision_trace, optimizer._solver,
                                                   self.config.get("ORIGINAL_CONFIG_BYTES"),
                                                   self._reserve_input.binding)
        self._solver_proof = json.dumps(proof, sort_keys=True, separators=(",", ":")).encode()
        return json.loads(self._solver_proof)

    def _automation_digest(self, startup_guard):
        context = self.automation_context
        if context is None:
            if startup_guard is not None:
                raise ValueError("Unexpected production startup guard without native context")
            return None
        if self._solver_proof is None or self._solver_optimizer is None:
            raise ValueError("Native production response requires completed solver binding checks")
        from native_automation_startup import NativeStartupGuard
        if (type(startup_guard) is not NativeStartupGuard or
                startup_guard.matches_context(context, self._original_input) is not True):
            raise ValueError("Native production response requires the exact original startup guard")
        startup = startup_guard.verify_imports()
        if (type(startup) is not dict or
                startup.get("qualification_sha256") != context["qualification_sha256"] or
                startup.get("runtime_manifest_sha256") != context["runtime_manifest_sha256"] or
                startup.get("input_sha256") != self._reserve_input.binding.input_sha256):
            raise ValueError("Native production startup proof differs from its original context")
        solver = self.verify_solver_binding(self._solver_optimizer)
        if solver["automation_qualification_sha256"] != context["qualification_sha256"]:
            raise ValueError("Native production solver proof differs from its original context")
        return context["qualification_sha256"]

    @property
    def checked_request(self):
        return self._checked_request

    @property
    def decision_trace(self):
        """Exact values used by this native invocation; private evidence only."""
        return self._quality_trace

    @property
    def plan_id(self) -> int:
        return self._plan_id

    @property
    def plan_template_sha256(self) -> str | None:
        """Echo the native request's template identity without recomputing XML."""
        if self._plan_id < 0:
            return None
        clusters = self.scheduler_driver_action.cluster_pool.cluster
        matches = [cluster for cluster in clusters if int(cluster.id) == self._plan_id]
        if len(matches) != 1:
            raise ValueError("Optimization request must identify exactly one cluster")
        digest = getattr(matches[0], "template_sha256", None)
        if digest is not None and (len(digest) != 64 or any(
                c not in "0123456789abcdef" for c in digest)):
            raise ValueError("Invalid native cluster template SHA-256")
        return digest

    @property
    def plan_eligibility(self) -> dict[tuple[int, int], str] | None:
        """Echo only the candidate identities captured in native optimizer input."""
        native = self.scheduler_driver_action.one_drs_eligibility
        if native is None:
            return None  # Legacy input stays explicitly unbound.
        allowed = {}
        for vm in self.scheduler_driver_action.requirements.vm:
            if type(vm.id) is not int or vm.id < 0 or vm.id in allowed or vm.hosts is None:
                raise ValueError("Invalid native eligibility requirement identity")
            allowed[vm.id] = set(vm.hosts.id)
        tokens = {}
        for candidate in native.candidate:
            vm_id, host_id, digest = candidate.vm_id, candidate.host_id, candidate.sha256
            if (type(vm_id) is not int or type(host_id) is not int or vm_id < 0 or host_id < 0
                    or host_id not in allowed.get(vm_id, set())
                    or not isinstance(digest, str) or len(digest) != 64
                    or any(c not in "0123456789abcdef" for c in digest)
                    or (vm_id, host_id) in tokens):
                raise ValueError("Invalid or duplicate native eligibility candidate")
            tokens[(vm_id, host_id)] = digest
        return tokens

    @classmethod
    def _resolve_solver_path(cls, path: str, machine: str | None = None) -> str:
        machine = (platform.machine() if machine is None else machine).lower()
        arch = cls.ARCH_MAP.get(machine)
        if arch is None:
            arch = "i64"
            cls.log_general(
                "WARNING",
                f"Unsupported architecture '{machine}', defaulting to '{arch}'.",
            )
        return path.replace("$arch", arch)

    @staticmethod
    def log_general(level: str, message: str):
        # Format: "LEVEL: <message>"
        sys.stderr.write(f"{level}: {message}\n")

    @staticmethod
    def log_vm(level: str, vm_id: int, message: str):
        # Format: "LEVEL: [vm_id] <message>"
        sys.stderr.write(f"{level}: {vm_id} {message}\n")

    @classmethod
    def _load_config(cls, mode: str, decision_evidence=None) -> dict:
        original_config = None
        try:
            if decision_evidence is None:
                with open(cls.CONFIG_FILE_PATH, "r") as file:
                    config_data = yaml.safe_load(file)
            else:
                # Parse the single exact read retained by the private recorder.
                original_config = decision_evidence.load_config(cls.CONFIG_FILE_PATH)
                config_data = yaml.safe_load(original_config)
        except Exception as e:
            if decision_evidence is not None:
                raise
            cls.log_general("ERROR", f"Error loading config: {e}")
            sys.exit(1)

        # Select Policy based on mode
        mode_config = config_data.get(mode.upper(), {})
        default_mode_config = cls.DEFAULT_CONFIG.get(mode.upper(), {})

        if not mode_config:
            cls.log_general(
                "WARNING",
                f"Missing {mode} configuration. Using default options.",
            )
            mode_config = default_mode_config.copy()
        else:
            for key, value in default_mode_config.items():
                if key == "WEIGHTS":
                    continue
                mode_config.setdefault(key, value)

        # Optimizer solver
        default_solver = cls.DEFAULT_CONFIG["DEFAULT_SCHED"]
        default_sched = config_data.get("DEFAULT_SCHED", {})
        solver_name = default_sched.get("SOLVER", "").upper()
        solver_path = default_sched.get("SOLVER_PATH", None)
        configured_name, configured_path = default_sched.get("SOLVER"), solver_path
        fallback_used = False
        if solver_name not in cls.SOLVERS or not solver_path:
            fallback_used = True
            cls.log_general(
                "WARNING",
                f"Invalid or missing solver '{solver_name}' at '{solver_path}'. Using default.",
            )
            solver_name, solver_path = (
                default_solver["SOLVER"],
                default_solver["SOLVER_PATH"],
            )
        architecture = platform.machine()
        solver_path = cls._resolve_solver_path(solver_path, architecture)
        solver = cls.SOLVERS[solver_name](msg=False, timeLimit=60, path=solver_path)
        if not solver.available():
            cls.log_general("ERROR", f"Solver {solver_name} is not available.")
            sys.exit(1)

        # Schedule configuration
        sched_config = {}
        sched_config["MEMORY_SYSTEM_DS_SCALE"] = config_data.get(
            "MEMORY_SYSTEM_DS_SCALE", cls.DEFAULT_CONFIG["MEMORY_SYSTEM_DS_SCALE"]
        )
        sched_config["DIFFERENT_VNETS"] = config_data.get(
            "DIFFERENT_VNETS", cls.DEFAULT_CONFIG["DIFFERENT_VNETS"]
        )
        sched_config["PREDICTIVE"] = cls._predictive_weight(config_data.get(
            "PREDICTIVE", cls.DEFAULT_CONFIG["PREDICTIVE"]
        ))
        resilience = cls.DEFAULT_CONFIG["RESILIENCE"].copy()
        resilience.update(config_data.get("RESILIENCE", {}) or {})
        sched_config["RESILIENCE"] = resilience

        return {
            "MODE": mode_config,
            "SOLVER": solver,
            "ORIGINAL_CONFIG_BYTES": original_config,
            "SOLVER_SELECTION": ({
                "config_sha256": hashlib.sha256(original_config).hexdigest(),
                "configured_name": configured_name, "configured_path": configured_path,
                "effective_name": solver_name, "resolved_path": solver_path,
                "architecture": architecture, "fallback_used": fallback_used,
            } if original_config is not None else None),
            **sched_config,
        }

    def build_optimizer(self) -> ILPOptimizer:
        benefit_policy = None
        benefit_inputs = None
        cooldown_vm_ids = set()
        if self.mode.upper() == "PLACE":
            criteria = self.config["MODE"]["POLICY"].lower()
            if criteria.upper() == "BALANCE":
                weights = self.config["MODE"].get(
                    "WEIGHTS", self.DEFAULT_CONFIG[self.mode.upper()]["WEIGHTS"]
                )
                criteria = self._normalize_weights(weights)
            allowed_migrations = -1
            allowed_host_migrations = -1
            allowed_storage_migrations = 0
            migration_cooldown_seconds = 0
            migration_priority = None
        else:
            cluster_config = self._parse_cluster()
            # An actual ONE_DRS vector is a complete quality-policy boundary.
            # Missing fields must not enable an unobserved global fallback.
            benefit_policy = parse_benefit_policy(cluster_config)
            policy = cluster_config.get(
                "POLICY", self.config["MODE"]["POLICY"]
            )
            allowed_migrations = cluster_config.get(
                "MIGRATION_THRESHOLD",
                self.config["MODE"]["MIGRATION_THRESHOLD"]
            )
            allowed_host_migrations = cluster_config.get(
                "HOST_MIGRATION_THRESHOLD",
                self.config["MODE"]["HOST_MIGRATION_THRESHOLD"],
            )
            allowed_storage_migrations = cluster_config.get(
                "DS_MIGRATION_THRESHOLD",
                self.config["MODE"]["DS_MIGRATION_THRESHOLD"],
            )
            migration_cooldown_seconds = cluster_config.get(
                "MIGRATION_COOLDOWN_SECONDS",
                self.config["MODE"].get("MIGRATION_COOLDOWN_SECONDS", 0),
            )
            smp = self.config["MODE"].get("PRIORITIZE_STORAGE_MIGRATIONS", "")
            if smp is True or str(smp).upper() == "YES":
                migration_priority = "storage"
            else:
                migration_priority = "host"
            self.config["PREDICTIVE"] = self._effective_predictive(
                cluster_config, self.config["PREDICTIVE"]
            )
            criteria = (
                self._normalize_weights(cluster_config["WEIGHTS"])
                if policy.upper() == "BALANCE"
                else policy.lower()
            )
            self._plan_id = self.scheduler_driver_action.cluster_pool.cluster[0].id
        resilience_config = self.config["RESILIENCE"].copy()
        # Resilience is a cluster admission contract, so it must govern both
        # initial PLACE and later OPTIMIZE operations. Restricting cluster
        # overrides to OPTIMIZE would let a new VM bypass N+K admission.
        cluster_resilience = self._parse_cluster()
        for key in resilience_config:
            if (
                key in cluster_resilience
                and cluster_resilience[key] is not None
            ):
                resilience_config[key] = cluster_resilience[key]

        if self._reserve_input is not None:
            # Native explicit NO is the unprotected authority. Native YES must
            # supply the complete hard policy; no unfenced global fallback.
            resilience_config = self.DEFAULT_CONFIG["RESILIENCE"].copy()
            resilience_config.update(self._reserve_input.policy)

        max_group_migrations = int(
            resilience_config["MAX_GROUP_MIGRATIONS"]
        )
        resilience_policy = ResiliencePolicy(
            enabled=(
                resilience_config["ENABLED"] is True
                or str(resilience_config["ENABLED"]).upper() == "YES"
            ),
            host_failure_tolerance=int(
                resilience_config["HOST_FAILURE_TOLERANCE"]
            ),
            failure_domain_tolerance=int(
                resilience_config["FAILURE_DOMAIN_TOLERANCE"]
            ),
            cpu_reserve_percent=float(
                resilience_config["CPU_RESERVE_PERCENT"]
            ),
            memory_reserve_percent=float(
                resilience_config["MEMORY_RESERVE_PERCENT"]
            ),
            min_healthy_hosts=max(
                1, int(resilience_config["MIN_HEALTHY_HOSTS"])
            ),
            failure_domain_spread=(
                resilience_config["FAILURE_DOMAIN_SPREAD"] is True
                or str(resilience_config["FAILURE_DOMAIN_SPREAD"]).upper()
                == "YES"
            ),
            require_failure_domain_labels=(
                resilience_config["REQUIRE_FAILURE_DOMAIN_LABELS"] is True
                or str(
                    resilience_config["REQUIRE_FAILURE_DOMAIN_LABELS"]
                ).upper()
                == "YES"
            ),
            combined_failure_modes=(
                resilience_config["COMBINED_FAILURE_MODES"] is True
                or str(
                    resilience_config["COMBINED_FAILURE_MODES"]
                ).upper()
                == "YES"
            ),
            max_group_migrations=(
                None if max_group_migrations < 0 else max_group_migrations
            ),
            max_failure_scenarios=max(
                1, int(resilience_config["MAX_FAILURE_SCENARIOS"])
            ),
        )
        fixed_domain_peers = {}
        (
            vmg,
            affined_hosts,
            anti_affined_hosts,
            resilience_affined_hosts,
            resilience_anti_affined_hosts,
        ) = self._parse_vm_groups(fixed_domain_peers)
        vm_reqs_dict = self._parse_vm_requirements()
        production_only = self._parse_cluster().get("PRODUCTION_ONLY", False)
        if production_only:
            for cluster in self.scheduler_driver_action.cluster_pool.cluster:
                capability = cluster.one_drs_production_capabilities
                if capability is None or (
                    capability.version, capability.selector, capability.accounting,
                    capability.recovery, capability.cascade, capability.fencing,
                ) != (
                    1, "EXACT_USER_TEMPLATE_PRODUCTION", "ALL_SURVIVING_RESIDENTS",
                    "NATIVE_FENCED_PRODUCTION_ONLY", "HOLD_OPTIMIZATION_REVALIDATE_RECOVERY",
                    "DUAL_AUTHORITY_PHYSICAL_EVIDENCE_V3_SURVIVOR_SCOPE",
                ):
                    raise ValueError("Native production selector/fencing capability is unavailable")
        vm_pool_by_id = {
            int(vm.id): vm for vm in self.scheduler_driver_action.vm_pool.vm
        }

        # Recovery admission must preserve explicit VMGroup host policies, but
        # it must not inherit optimizer-only exclusions derived from the
        # current placement of peer VMs. Anti-affinity between VMs is modeled
        # directly by validate_resilience() across each failure scenario.
        resilience_vm_reqs_dict = vm_reqs_dict.copy()

        def apply_host_constraints(requirements, host_affined, host_anti_affined):
            for vm_req in self.scheduler_driver_action.requirements.vm:
                # Independently apply both native host constraints. Their
                # coexistence must never discard a deny-set or restore a host
                # excluded by native authorization / SCHED_REQUIREMENTS.
                new_host_ids = requirements[vm_req.id].host_ids
                if vm_req.id in host_affined:
                    new_host_ids = new_host_ids & host_affined[vm_req.id]
                if vm_req.id in host_anti_affined:
                    new_host_ids = new_host_ids - host_anti_affined[vm_req.id]
                requirements[vm_req.id] = replace(
                    requirements[vm_req.id], host_ids=new_host_ids
                )

        apply_host_constraints(vm_reqs_dict, affined_hosts, anti_affined_hosts)
        apply_host_constraints(
            resilience_vm_reqs_dict,
            resilience_affined_hosts,
            resilience_anti_affined_hosts,
        )

        host_capacities = self._parse_host_capacities(production_only=production_only)
        if resilience_policy.failure_domain_spread:
            self._apply_fixed_domain_peers(vm_reqs_dict, host_capacities,
                                           fixed_domain_peers, resilience_policy.require_failure_domain_labels, vmg)

        confidential_fixed = {
            vid for vid, req in vm_reqs_dict.items()
            if req.native_movement_restricted and req.state is not VMState.PENDING
        }
        fixed_residents = set(confidential_fixed)
        if self._reserve_input is not None:
            # Live pinning does not erase qualified crash-recovery destinations
            # from the independent resilience requirement map captured above.
            fixed_residents.update(self._reserve_input.live_pinned_ids)
        if self._reserve_input is not None and self.mode.upper() == "PLACE":
            fixed_residents.update(self._reserve_input.background_ids)
            if production_only and self._reserve_input.recovery_only:
                for vid in set(vm_reqs_dict) - fixed_residents:
                    if not self._production_vm(vm_pool_by_id[vid]):
                        raise ValueError("Native recovery requires an explicit production tag")
        if production_only and self.mode.upper() == "OPTIMIZE":
            fixed_residents.update(
                vid for vid in vm_reqs_dict if not self._production_vm(vm_pool_by_id[vid])
            )
        if self.mode.upper()=="OPTIMIZE":
            fixed_residents.update(vid for vid, req in vm_reqs_dict.items()
                                   if req.state is not VMState.PENDING and
                                   self._vm_migration_blocked(vm_pool_by_id[vid]))
        if fixed_residents:
            for vid in fixed_residents:
                requirement = vm_reqs_dict.get(vid)
                current_host = self._curr_alloc.get(vid)
                if requirement is None or current_host is None or requirement.state is VMState.PENDING:
                    raise ValueError("Native resident context lacks current placement custody")
                current_ds = self._used_shared_dstores.get(vid, self._used_local_dstores.get(vid))
                fixed_storage = {}
                for key, storage in requirement.storage.items():
                    if vid in self._used_shared_dstores:
                        if current_ds not in storage.shared_dstore_ids:
                            raise ValueError("Native resident shared datastore is no longer eligible")
                        fixed_storage[key] = replace(storage, shared_dstore_ids=[current_ds], local_dstore_ids={})
                    else:
                        if current_ds is None or storage.local_dstore_ids is None or current_ds not in storage.local_dstore_ids.get(current_host, []):
                            raise ValueError("Native resident local datastore is no longer eligible")
                        fixed_storage[key] = replace(storage, shared_dstore_ids=[], local_dstore_ids={current_host: [current_ds]})
                vm_reqs_dict[vid] = replace(requirement, host_ids=requirement.host_ids & {current_host}, storage=fixed_storage)
                if vid in confidential_fixed:
                    # Distinguish a confidentiality prohibition from a
                    # temporary live pin: do not claim crash recovery of
                    # this resident at a destination that cannot run it.
                    original = resilience_vm_reqs_dict[vid]
                    resilience_vm_reqs_dict[vid] = replace(
                        original, host_ids=original.host_ids & {current_host}, storage=fixed_storage
                    )

        if allowed_migrations == -1:
            migrations = None
        else:
            migrations = allowed_migrations
        if allowed_host_migrations == -1:
            host_migrations = None
        else:
            host_migrations = allowed_host_migrations
        if allowed_storage_migrations == -1:
            storage_migrations = None
        else:
            storage_migrations = allowed_storage_migrations

        stranded = self._reserve_input.stranded if self._reserve_input is not None else ()
        stranded_ids = {vm.vm_id for vm in stranded}
        unplaced_group_ids = (self._reserve_input.unplaced_group_ids
                              if self._reserve_input is not None else frozenset())
        if stranded_ids and (not production_only or not self._reserve_input.recovery_only or
                             stranded_ids & vm_reqs_dict.keys() or
                             any(self._curr_alloc.get(vm.vm_id) != vm.host_id for vm in stranded)):
            raise ValueError("Stranded inventory cannot become optimizer demand")
        curr_placement = self._build_current_placement(
            {vid: hid for vid, hid in self._curr_alloc.items()
             if vid not in stranded_ids and vid not in unplaced_group_ids},
            self._used_local_dstores,
            self._used_shared_dstores,
            vm_reqs_dict,
        )


        # Sample once at the existing cooldown decision boundary. Retention is
        # observational: the same clock and effective knobs drive the existing
        # native rules, including when cooldown is disabled.
        recording = getattr(self, "_decision_evidence", None) is not None
        now = (int(time.time()) if self.mode.upper() == "OPTIMIZE" and
               (migration_cooldown_seconds > 0 or recording or benefit_policy is not None) else 0)
        self._quality_trace = {
            "decision_unix_seconds": now,
            "mode": self.mode.upper(),
            "solver_selection": self.config.get("SOLVER_SELECTION"),
            "criteria": criteria,
            "allowed_migrations": migrations,
            "allowed_host_migrations": host_migrations,
            "allowed_storage_migrations": storage_migrations,
            "migration_priority": migration_priority,
            "migration_cooldown_seconds": migration_cooldown_seconds,
            "predictive": self.config["PREDICTIVE"],
            "memory_system_ds_scale": self.config["MEMORY_SYSTEM_DS_SCALE"],
            "different_vnets": self.config["DIFFERENT_VNETS"],
            "cooldown_decisions": [],
            "benefit_policy": benefit_policy,
        } if recording else {}

        if benefit_policy is not None:
            benefit_inputs, cooldown_vm_ids = observe_benefit_inputs(
                self.scheduler_driver_action, list(vm_reqs_dict.values()),
                curr_placement, host_capacities, criteria, benefit_policy,
                now, migration_cooldown_seconds,
            )
            if recording:
                self._quality_trace["benefit_inputs"] = benefit_inputs
                self._quality_trace["cooldown_decisions"] = [
                    {"vm_id": vm_id, "held": vm_id in cooldown_vm_ids,
                     "application": "NATIVE_BENEFIT_PHASES"}
                    for vm_id, requirement in sorted(vm_reqs_dict.items())
                    if requirement.state is not VMState.PENDING
                ]

        # A healthy-host migration cooldown is only an optimization
        # disruption guard; it must never remove recovery destinations from
        # N+K admission. resilience_vm_reqs_dict already contains only the
        # static host constraints that also apply during recovery.
        if (self.mode.upper() == "OPTIMIZE" and migration_cooldown_seconds > 0
                and benefit_policy is None):
            healthy_ids = {host.id for host in host_capacities if host.healthy}
            vm_pool = {
                int(vm.id): vm
                for vm in self.scheduler_driver_action.vm_pool.vm
            }
            for vm_id, vm_req in tuple(vm_reqs_dict.items()):
                current_host = self._curr_alloc.get(vm_id)
                vm_obj = vm_pool.get(vm_id)
                history = (
                    vm_obj.history_records.history
                    if vm_obj is not None and vm_obj.history_records
                    else []
                )
                if not history:
                    if recording:
                        self._quality_trace["cooldown_decisions"].append({
                            "vm_id": vm_id, "held": False, "history_available": False,
                        })
                    continue
                latest = max(history, key=lambda item: int(item.seq or 0))
                started = int(latest.stime or 0)
                held = migration_cooldown_holds(
                    current_host=current_host,
                    eligible_host_ids=vm_req.host_ids,
                    healthy_host_ids=healthy_ids,
                    last_placement_time=started,
                    cooldown_seconds=migration_cooldown_seconds,
                    now=now,
                )
                if recording:
                    self._quality_trace["cooldown_decisions"].append({
                        "vm_id": vm_id, "current_host": current_host,
                        "latest_history_seq": int(latest.seq or 0), "latest_stime": started,
                        "current_host_healthy": current_host in healthy_ids,
                        "current_host_eligible": vm_req.host_ids is None or current_host in vm_req.host_ids,
                        "held": held, "history_available": True,
                    })
                if not held:
                    continue
                vm_reqs_dict[vm_id] = replace(
                    vm_req, host_ids={current_host}
                )
                self.log_vm(
                    "INFO",
                    vm_id,
                    "Host migration suppressed by OneDRS cooldown; "
                    f"{migration_cooldown_seconds - (now - started)}s remaining",
                )

        if production_only and self.mode.upper() == "OPTIMIZE" and any(
            not host.healthy for host in host_capacities
        ):
            raise ValueError("Production optimization is held until every cluster host is admitted healthy; only fenced recovery may proceed during a cascade")
        resilience_vm_requirements = []
        for vm_req in resilience_vm_reqs_dict.values():
            vm_obj = vm_pool_by_id.get(vm_req.id)
            if vm_obj is not None and self._vm_resilience_exempt(vm_obj):
                if production_only:
                    raise ValueError("Production policy accounts for all resident commitments; resilience exemptions are unsupported")
                if self._reserve_input is not None and resilience_policy.enabled:
                    raise ValueError("Native protected outcome cannot yet certify resilience-exempt resident custody")
                self.log_vm(
                    "INFO",
                    vm_req.id,
                    "Excluded from LayerSentry resilience admission by "
                    "LAYERSENTRY_DRS_RESILIENCE_EXEMPT=YES",
                )
                continue
            resilience_vm_requirements.append(vm_req)

        background = self._reserve_input.background_ids if self._reserve_input is not None else frozenset()
        recovery = frozenset(
            vid for vid, vm in vm_pool_by_id.items()
            if vid not in background and (vm.state, vm.lcm_state, vm.resched) == (3, 16, 1)
            and vid in resilience_vm_reqs_dict
        ) if self._reserve_input is not None and self._reserve_input.recovery_only else frozenset()
        degraded = bool(self._reserve_input is not None and self._reserve_input.recovery_only and resilience_policy.enabled)
        if (resilience_policy.enabled and not degraded
                and (resilience_policy.host_failure_tolerance > 0
                     or resilience_policy.failure_domain_tolerance > 0)
                and any(req.native_movement_restricted for req in resilience_vm_requirements)):
            # An ordinary native N+K fit is not proof of confidential
            # cold restart, key release or a safe PCI move. Existing
            # explicit non-production exemptions retain owner semantics.
            raise ValueError("Unqualified protected workload cannot acquire a native HA recovery guarantee")
        if degraded:
            selected = set(vm_reqs_dict) - set(background)
            if not recovery or selected != set(recovery):
                raise ValueError("Native degraded recovery input contains discretionary or new demand")
            self.log_general("INFO", "Native recovery proposal requires outcome validation; configured failure tolerances remain unchanged and spare protection is DEGRADED")
            if stranded:
                self.log_general("INFO", f"{len(stranded)} fenced UNKNOWN residents remain held on failed sources; recovery does not include them")
        else:
            report = validate_resilience(
                host_capacities,
                resilience_vm_requirements,
                resilience_policy,
                vm_groups=vmg,
            )
            self.log_general(
                "INFO",
                "Resilience input validation passed: "
                f"healthy_hosts={report.healthy_hosts} "
                f"host_failures={report.host_failure_tolerance} "
                f"domain_failures={report.failure_domain_tolerance}",
            )
        self._reserve_state = (host_capacities, resilience_vm_requirements, resilience_policy, vmg, background, recovery, degraded)
        if recording:
            self._quality_trace["resilience"] = resilience_config.copy()
            self._quality_trace["recovery_only"] = degraded

        self._confidential_requirements = vm_reqs_dict.copy()
        return ILPOptimizer(
            current_placement=curr_placement,
            vm_requirements=list(vm_reqs_dict.values()),
            vm_groups=vmg,
            # Never offer ERROR/DISABLED/OFFLINE hosts as placement targets.
            # They remain in the resilience inventory so existing failures are
            # accounted for, but OneDRS may place only on MONITORED hosts.
            host_capacities=[
                host for host in host_capacities if host.healthy
            ],
            dstore_capacities=self._parse_shared_dstore_capacities(),
            image_dstore_capacities=self._parse_image_dstore_capacities(),
            vnet_capacities=self._parse_vnet_capacities(),
            criteria=criteria,
            preemptive=False,
            allowed_migrations=migrations,
            allowed_host_migrations=host_migrations,
            allowed_storage_migrations=storage_migrations,
            migration_priority=migration_priority,
            failure_domain_spread=resilience_policy.failure_domain_spread,
            max_group_migrations=resilience_policy.max_group_migrations,
            solver=self.config["SOLVER"],
            benefit_policy=benefit_policy,
            benefit_inputs=benefit_inputs,
            cooldown_vm_ids=cooldown_vm_ids,
        )

    def _parse_vm_requirements(self) -> dict[int, VMRequirements]:
        vm_requirements = {}
        # Never let duplicate identities overwrite one another or silently
        # omit a required VM. This is native snapshot validation, not a grant
        # to change workload power-state, placement or protection policy.
        vm_pool = {}
        for vm in self.scheduler_driver_action.vm_pool.vm:
            if type(vm.id) is not int or vm.id < 0:
                raise ValueError("invalid native VM identity")
            if vm.id in vm_pool:
                raise ValueError(f"duplicate native VM identity {vm.id}")
            vm_pool[vm.id] = vm

        required_ids = set()
        for vm_req in self.scheduler_driver_action.requirements.vm:
            if type(vm_req.id) is not int or vm_req.id < 0:
                raise ValueError("invalid native VM requirement")
            if vm_req.id in required_ids:
                raise ValueError(f"duplicate native VM requirement {vm_req.id}")
            required_ids.add(vm_req.id)
        for vm_req in self.scheduler_driver_action.requirements.vm:
            vm = vm_pool.get(vm_req.id)
            if vm is None:
                raise ValueError(f"required VM {vm_req.id} is absent from native snapshot")
            try:
                vm_state = self._map_vm_requirement_state(vm, vm_req)
            except ValueError as error:
                raise ValueError(f"VM {vm_req.id}: {error}") from error
            profile = self._confidential_profiles.get(vm.id, UNKNOWN)
            restricted = vm.id in self._confidential_restricted or profile != STANDARD
            if restricted and vm_state is VMState.RESCHED:
                raise ValueError("Native failed-host recovery is not qualified for protected workload")
            sys_storage, img_storage = self._build_vm_storage(vm, vm_req)
            cpu_current = float(vm.monitoring.cpu or 0)
            cpu_forecast = float(vm.monitoring.cpu_forecast or 0)
            net_current = float(vm.monitoring.nettx_bw or 0) + float(
                vm.monitoring.netrx_bw or 0
            )
            net_forecast = float(vm.monitoring.nettx_bw_forecast or 0) + float(
                vm.monitoring.netrx_bw_forecast or 0
            )
            disk_current = float(vm.monitoring.diskrdbytes_bw or 0) + float(
                vm.monitoring.diskwrbytes_bw or 0
            )
            disk_forecast = float(
                vm.monitoring.diskrdbytes_bw_forecast or 0
            ) + float(vm.monitoring.diskwrbytes_bw_forecast or 0)
            # Predictive factor only for 'optimize'
            cpu_usage = (
                self._apply_predictive_adjustment(cpu_current, cpu_forecast)
                if self.mode.upper() == "OPTIMIZE"
                else cpu_current
            ) / 100.0
            net_usage = (
                self._apply_predictive_adjustment(net_current, net_forecast)
                if self.mode.upper() == "OPTIMIZE"
                else net_current
            )
            disk_usage = (
                self._apply_predictive_adjustment(disk_current, disk_forecast)
                if self.mode.upper() == "OPTIMIZE"
                else disk_current
            )

            host_ids = set(vm_req.hosts.id)
            memory = int(vm.template.memory)
            if profile != STANDARD:
                memory += OVERHEAD_MIB
                if vm_state is VMState.PENDING:
                    host_ids = {
                        hid for hid in host_ids
                        if profile in PROFILES
                        and self._confidential_capacity.get(hid, HostEncryptionCapacity()).contexts.get(profile, 0) > 0
                        and self._confidential_capacity.get(hid, HostEncryptionCapacity()).free_memory_mib >= memory
                    }
            if self.mode.upper()=="OPTIMIZE" and self._vm_migration_blocked(vm):
                host_ids &= {self._curr_alloc.get(vm.id)}

            vm_requirements[int(vm_req.id)] = VMRequirements(
                id=int(vm_req.id),
                state=vm_state,
                memory=memory,
                cpu_ratio=float(vm.template.cpu),
                cpu_usage=cpu_usage,
                storage=sys_storage,
                image_storage=img_storage,
                disk_usage=disk_usage,
                pci_devices=self._build_pci_devices_requirements(
                    vm.template.pci
                ),
                host_ids=host_ids,
                share_vnets=not self.config["DIFFERENT_VNETS"],
                nic_matches={nic.id: nic.vnets.id for nic in vm_req.nic},
                net_usage=net_usage,
                confidential_profile=profile,
                native_movement_restricted=restricted,
            )
        return vm_requirements

    def _parse_vm_groups(self, fixed_domain_peers=None) -> tuple[
        list[VMGroup], dict[int, set[int]], dict[int, set[int]],
        dict[int, set[int]], dict[int, set[int]],
    ]:
        # Native VMGroup definitions remain the authority. These are temporary
        # optimizer constraints, not a separate membership or placement store.
        required_ids = {vm.id for vm in self.scheduler_driver_action.requirements.vm}
        # Native reserve parsing has reconciled every canonical role and
        # exact V3-fenced stranded history. These members remain in all group
        # definitions, but a physically excluded source is not a fixed live
        # peer. Future recovery must satisfy the unchanged native rules.
        stranded_ids = ({vm.vm_id for vm in self._reserve_input.stranded}
                        if self._reserve_input is not None else set())
        unplaced_group_ids = (self._reserve_input.unplaced_group_ids
                              if self._reserve_input is not None else frozenset())
        members = {}
        for vm in self.scheduler_driver_action.vm_pool.vm:
            if not vm.template.vmgroup:
                continue
            attrs = {
                child.qname.upper(): child.text
                for child in vm.template.vmgroup.children
            }
            gid, role = int(attrs.get("VMGROUP_ID")), attrs.get("ROLE")
            if gid < 0 or not role:
                raise ValueError("Invalid native VMGroup membership")
            members.setdefault(gid, {}).setdefault(role, set()).add(vm.id)

        native_groups = {
            int(group.id): group
            for group in self.scheduler_driver_action.vm_group_pool.vm_group
        }
        if set(members) - set(native_groups):
            raise ValueError("Native VMGroup definition is missing")

        affined_sets, anti_sets = [], set()
        static_affined_hosts, static_anti_affined_hosts = {}, {}

        def host_ids(value):
            result = {int(item.strip()) for item in value.split(",")}
            if any(hid < 0 for hid in result):
                raise ValueError("Invalid native VMGroup host constraint")
            return result

        for gid, role_members in members.items():
            group = native_groups[gid]
            roles = {role.name: role for role in group.roles.role}
            if set(role_members) - set(roles):
                raise ValueError("Native VMGroup role is missing")

            for name, role in roles.items():
                ids = role_members.get(name, set())
                # HOST_AFFINED and HOST_ANTI_AFFINED may coexist. Preserve both
                # for optimizer and resilience projections; neither widens the
                # native authorization / scheduling-requirements candidates.
                for value, destination in (
                    (role.host_affined, static_affined_hosts),
                    (role.host_anti_affined, static_anti_affined_hosts),
                ):
                    if value is not None and value.strip():
                        hosts = host_ids(value)
                        for vm_id in ids:
                            destination[vm_id] = set(hosts)
                policy = (role.policy or "").upper()
                if ids and policy == "AFFINED":
                    affined_sets.append(set(ids))
                elif ids and policy == "ANTI_AFFINED":
                    anti_sets.add(frozenset(ids))

            # xsdata represents the native empty <TEMPLATE/> as an empty
            # string. Role policies remain effective without group-level rules.
            if group.template is None or (
                    isinstance(group.template, str) and not group.template.strip()):
                continue
            if not hasattr(group.template, "children"):
                raise ValueError("Invalid native VMGroup template")
            for attribute in group.template.children:
                policy = attribute.qname.upper()
                if policy not in ("AFFINED", "ANTI_AFFINED"):
                    continue
                # Native VMGroupRoles::names_to_ids splits commas and trims
                # each role. A comma followed by a space is not required.
                names = sorted({name.strip() for name in (attribute.text or "").split(",")})
                if any(not name or name not in roles for name in names):
                    raise ValueError("Native VMGroup rule references an unknown role")
                if policy == "AFFINED":
                    ids = set().union(*(role_members.get(name, set()) for name in names))
                    if ids:
                        affined_sets.append(ids)
                else:
                    # Inter-role anti-affinity excludes pairs across roles;
                    # it does not invent anti-affinity inside a role whose
                    # native POLICY is absent. Intra-role rules are above.
                    for index, left in enumerate(names):
                        for right in names[index + 1:]:
                            for a in role_members.get(left, set()):
                                for b in role_members.get(right, set()):
                                    anti_sets.add(frozenset((a, b)))

        # Merge affinity transitively without mutating an iterated list. The
        # existing components are disjoint, so a union cannot miss a prior one.
        components = []
        for ids in affined_sets:
            merged, remaining = set(ids), []
            for component in components:
                if merged & component:
                    merged |= component
                else:
                    remaining.append(component)
            components = remaining + [merged]

        affined_hosts = {vid: set(hosts) for vid, hosts in static_affined_hosts.items()}
        anti_affined_hosts = {vid: set(hosts) for vid, hosts in static_anti_affined_hosts.items()}
        constraints = [(True, ids) for ids in components]
        constraints += [(False, set(ids)) for ids in anti_sets]
        constraints.sort(key=lambda item: (not item[0], tuple(sorted(item[1]))))
        result = []
        for affined, ids in constraints:
            required = ids & required_ids
            if not required:
                continue
            fixed_hosts = {
                self._curr_alloc[vid] for vid in ids - required_ids
                if vid not in stranded_ids and vid not in unplaced_group_ids
                and vid in self._curr_alloc and self._curr_alloc[vid] >= 0
            }
            for vm_id in required:
                if affined and fixed_hosts:
                    # Every fixed affined peer must be compatible. Conflicting
                    # fixed placements cannot authorize either arbitrary host.
                    allowed = fixed_hosts if len(fixed_hosts) == 1 else set()
                    if vm_id in affined_hosts:
                        affined_hosts[vm_id] &= allowed
                    else:
                        affined_hosts[vm_id] = set(allowed)
                elif not affined and fixed_hosts:
                    anti_affined_hosts.setdefault(vm_id, set()).update(fixed_hosts)
                    if fixed_domain_peers is not None:
                        fixed_domain_peers.setdefault(vm_id,set()).update(fixed_hosts)
            result.append(VMGroup(len(result), affined, set(required)))

        return (
            result, affined_hosts, anti_affined_hosts,
            static_affined_hosts, static_anti_affined_hosts,
        )

    @staticmethod
    def _apply_fixed_domain_peers(requirements, hosts, peers, require_labels, groups=()):
        # Live optimizer exclusions only. A fixed peer's current rack
        # must not erase a future recovery destination from N+K proof.
        domains = {host.id: host for host in hosts}
        affected = set(peers)
        if require_labels:
            affected.update(vm_id for group in groups if not group.affined for vm_id in group.vm_ids)
        for vm_id in affected:
            peer_ids = peers.get(vm_id, ())
            if any(peer not in domains for peer in peer_ids):
                raise ValueError("Native VMGroup fixed peer failure domain unavailable")
            if require_labels and any(not domains[peer].failure_domain_labeled for peer in peer_ids):
                raise ValueError("Native VMGroup fixed peer failure domain label required")
            excluded = {domains[peer].failure_domain or f"host:{peer}" for peer in peer_ids}
            allowed = {h.id for h in hosts
                       if (not require_labels or h.failure_domain_labeled)
                       and (h.failure_domain or f"host:{h.id}") not in excluded}
            req = requirements[vm_id]
            candidates = allowed if req.host_ids is None else req.host_ids & allowed
            requirements[vm_id] = replace(req, host_ids=candidates)

    @staticmethod
    def _host_failure_domain(host) -> tuple[str, bool]:
        keys = ("LAYERSENTRY_FAILURE_DOMAIN", "FAILURE_DOMAIN", "ZONE", "RACK")
        fields = {}
        for child in (host.template.children if host.template else []):
            name = child.qname
            if name.rsplit("}", 1)[-1].upper() not in keys:
                continue
            if (name not in keys or name in fields or
                    getattr(child, "children", None) or getattr(child, "attributes", None)):
                raise ValueError(f"Invalid or duplicate native failure-domain label on host {host.id}")
            value = str(child.text or "").strip(" \t\r\n")
            if len(value.encode("utf-8")) > 256 or any(ord(ch) < 32 or ord(ch) == 127 for ch in value):
                raise ValueError(f"Invalid native failure-domain label on host {host.id}")
            fields[name] = value
        chosen = next((fields[key] for key in keys if fields.get(key)), "")
        return chosen or f"host:{host.id}", bool(chosen)

    def _parse_host_capacities(self, *, production_only=False) -> list[HostCapacity]:
        result = []
        for host in self.scheduler_driver_action.host_pool.host:
            if self.mode.upper() == "PLACE":
                # An unobserved host must not be treated as an idle host.
                capacity = getattr(host.monitoring, "capacity", None)
                if (getattr(capacity, "used_memory", None) is None or
                        getattr(host.host_share, "cpu_usage", None) is None):
                    raise MissingPlacementObservations(
                        f"Host {host.id} lacks placement observations for memory or CPU"
                    )
            failure_domain, explicit_failure_domain = self._host_failure_domain(host)
            readiness = [
                child for child in (host.template.children if host.template else [])
                if child.qname.upper() in {"DRS_READY", "LAYERSENTRY_DRS_READY"}
            ]
            # Match the native candidate classifier: any explicit negative,
            # empty, malformed or duplicated readiness attribute holds the
            # host; production requires an explicit affirmative attribute.
            drs_ready = (
                (bool(readiness) or not production_only)
                and len({child.qname.upper() for child in readiness}) == len(readiness)
                and all(
                    not getattr(child, "children", None)
                    and not getattr(child, "attributes", None)
                    and str(child.text or "").strip().upper() in {"YES", "TRUE", "1"}
                    for child in readiness
                )
            )
            # Native HostShare and host monitoring memory are KiB; VM
            # TEMPLATE/MEMORY and OneDRS demand are MiB. Keep all three
            # host memory fields in MiB to avoid false HA admission/refusal.
            encryption = self._confidential_capacity.get(int(host.id), HostEncryptionCapacity())
            result.append(
                HostCapacity(
                    id=int(host.id),
                    memory=Capacity(
                        total=host.host_share.max_mem / 1024,
                        usage=self._apply_predictive_adjustment(
                            float(host.monitoring.capacity.used_memory or 0),
                            float(host.monitoring.capacity.used_memory_forecast or 0),
                        )
                        / 1024,
                    ),
                    cpu=Capacity(
                        total=host.host_share.max_cpu / 100,
                        usage=self._apply_predictive_adjustment(
                            float(host.host_share.cpu_usage or 0),
                            float(host.monitoring.capacity.used_cpu_forecast or 0),
                        )
                        / 100,
                    ),
                    dstores=self._parse_local_dstore_capacities(host),
                    net=Capacity(total=self._build_net_capacity(host), usage=0.0),
                    pci_devices=self._build_pci_devices(
                        host.host_share.pci_devices.pci
                    ),
                    cluster_id=int(host.cluster_id),
                    failure_domain=failure_domain,
                    failure_domain_labeled=bool(explicit_failure_domain),
                    # A recovered Host can remain MONITORED but explicitly
                    # withheld from DRS until storage/network/trust warm-up is
                    # complete.
                    healthy=self._host_drs_healthy(
                        int(host.state), drs_ready, qualified=self._reserve_input is not None
                    ),
                    committed_memory=float(host.host_share.mem_usage or 0) / 1024,
                    committed_cpu=float(host.host_share.cpu_usage or 0) / 100,
                    encryption_contexts=encryption.contexts,
                    encryption_free_memory_mib=encryption.free_memory_mib,
                )
            )
        return result

    @staticmethod
    def _observed_capacity_amount(value):
        # Native capacity counters are integers. Unknown is not zero; never
        # manufacture free space from a missing or malformed usage sample.
        return value if type(value) is int and 0 <= value <= 2**53-1 else None

    def _parse_local_dstore_capacities(self, host) -> dict[int, Capacity]:
        local_dstore_attrs = self._system_local_dstore_attrs
        caps: dict[int, Capacity] = {}
        observed = set()
        host_cluster_id = int(host.cluster_id)
        datastore_share = host.host_share.datastores
        amount = self._observed_capacity_amount
        for data in datastore_share.ds:
            if data.id not in local_dstore_attrs:
                continue
            if data.id in observed:
                raise ValueError("Duplicate native local datastore capacity")
            observed.add(data.id)
            attrs = local_dstore_attrs[data.id]
            # A stale HostShare entry cannot confer cluster membership.
            if host_cluster_id not in attrs.get("CLUSTERS", []):
                continue
            used = amount(data.used_mb)
            limit = attrs.get("LIMIT_MB")
            total = amount(data.total_mb if limit is None else limit)
            if used is None or total is None:
                continue
            caps[data.id] = Capacity(total=total, usage=used)

        generic_used = amount(datastore_share.used_disk)
        generic_free = amount(datastore_share.free_disk)
        for dstore_id, attrs in local_dstore_attrs.items():
            # Explicit but incomplete observations must not be replaced by
            # the generic host-disk fallback. That fallback is only for an
            # idle/unreported datastore with authoritative cluster membership.
            if dstore_id in observed or host_cluster_id not in attrs.get("CLUSTERS", []):
                continue
            limit = attrs.get("LIMIT_MB")
            if generic_used is None:
                continue
            if limit is None:
                if generic_free is None:
                    continue
                total = amount(generic_used + generic_free)
            else:
                total = amount(limit)
            if total is not None:
                caps[dstore_id] = Capacity(total=total, usage=generic_used)
        return caps

    def _parse_dstore_capacities(
            self, all_attrs: dict[int, dict[str, Any]]
        ) -> list[DStoreCapacity]:
        caps: list[DStoreCapacity] = []
        amount = self._observed_capacity_amount
        for id_, attrs in all_attrs.items():
            limit = attrs.get("LIMIT_MB")
            total = amount(attrs.get("TOTAL_MB") if limit is None else limit)
            used = amount(attrs.get("USED_MB"))
            if total is None or used is None:
                continue
            caps.append(DStoreCapacity(id=id_, size=Capacity(total, used),
                                       cluster_ids=attrs["CLUSTERS"]))
        return caps

    def _parse_shared_dstore_capacities(self) -> list[DStoreCapacity]:
        return self._parse_dstore_capacities(self._system_shared_dstore_attrs)

    def _parse_image_dstore_capacities(self) -> list[DStoreCapacity]:
        return self._parse_dstore_capacities(self._image_dstore_attrs)

    def _parse_vnet_capacities(self) -> list[VNetCapacity]:
        # Native USED_LEASES is the aggregate for the entire AR_POOL, not
        # the first address range. Empty or incomplete inventory supplies no
        # new lease capacity. Refuse duplicate identities, rather than
        # allowing a later observation to overwrite the first.
        caps = []
        seen = set()
        amount = self._observed_capacity_amount
        for vnet in self.scheduler_driver_action.vnet_pool.vnet:
            if amount(vnet.id) is None or vnet.id in seen:
                raise ValueError("Invalid or duplicate native virtual network identity")
            seen.add(vnet.id)
            used = amount(vnet.used_leases)
            ranges = vnet.ar_pool.ar if vnet.ar_pool is not None else []
            sizes = []
            observed_used = 0
            seen_ranges = set()
            complete = used is not None
            for ar in ranges:
                # Native AR_ID and per-range USED_LEASES are serialized
                # decimal strings. Reconcile the same aggregate before
                # making any newly allocatable addresses visible.
                identity = ar.ar_id
                if (not isinstance(identity, str) or not identity.isascii() or
                        not identity.isdecimal() or len(identity) > 10 or
                        str(int(identity)) != identity or int(identity) > 2**32-1 or
                        identity in seen_ranges):
                    raise ValueError("Invalid or duplicate native address range identity")
                seen_ranges.add(identity)
                size = amount(ar.size)
                used_text = ar.used_leases
                ar_used = (amount(int(used_text)) if isinstance(used_text, str)
                           and used_text.isascii() and used_text.isdecimal()
                           and len(used_text) <= 16 else None)
                if size is None or ar_used is None or ar_used > size:
                    complete = False
                    continue
                sizes.append(size)
                observed_used += ar_used
            total = amount(sum(sizes))
            if not complete or total is None or observed_used != used or used > total:
                continue
            caps.append(VNetCapacity(id=vnet.id, n_free_ip_addresses=total-used,
                                     cluster_ids=vnet.clusters.id))
        return caps

    def _parse_current_placement(self) -> dict[int, int]:
        alloc: dict[int, int] = {}
        for vm in self.scheduler_driver_action.vm_pool.vm:
            if vm_hist := vm.history_records.history:
                last_rec = max(vm_hist, key=lambda item: item.seq)
                alloc[int(vm.id)] = int(last_rec.hid)
        return alloc

    @staticmethod
    def _select_common_cluster_onedrs(clusters):
        if not clusters:
            raise ValueError(
                "OneDRS scheduler request is missing CLUSTER_POOL policy context"
            )

        selected = []
        signatures = []
        for cluster in clusters:
            one_drs = next(
                (
                    child
                    for child in (getattr(cluster.template, "children", None) or ())
                    if child.qname.upper() == "ONE_DRS"
                ),
                None,
            )
            selected.append(one_drs)
            if one_drs is None:
                signatures.append(None)
            else:
                signatures.append(
                    tuple(
                        sorted(
                            (
                                child.qname.upper(),
                                str(child.text or "").strip(),
                            )
                            for child in one_drs.children
                        )
                    )
                )

        if len(set(signatures)) != 1:
            raise ValueError(
                "OneDRS PLACE spans candidate clusters with different "
                "ONE_DRS policies; split placement or align cluster policy"
            )

        return selected[0]

    def _parse_cluster(self) -> dict:
        result = {}
        one_drs = self._select_common_cluster_onedrs(
            self.scheduler_driver_action.cluster_pool.cluster
        )
        if one_drs is None:
            return {
                **self.config["MODE"].copy(),
                "PREDICTIVE": self.config["PREDICTIVE"],
            }

        for child in one_drs.children:
            name = child.qname.upper()
            if name == "PRODUCTION_ONLY":
                if name in result or str(child.text).strip().upper() not in {"YES", "NO"}:
                    raise ValueError("Ambiguous native production workload policy")
                result[name] = str(child.text).strip().upper() == "YES"
            elif name in BENEFIT_FIELDS:
                if name in result:
                    raise ValueError("Duplicate native benefit policy field: " + name)
                result[name] = child.text.strip() if isinstance(child.text, str) else child.text
            elif name == "MIGRATION_THRESHOLD":
                result["MIGRATION_THRESHOLD"] = max(-1, int(child.text))
            elif name == "HOST_MIGRATION_THRESHOLD":
                result["HOST_MIGRATION_THRESHOLD"] = max(-1, int(child.text))
            elif name == "DS_MIGRATION_THRESHOLD":
                result["DS_MIGRATION_THRESHOLD"] = max(-1, int(child.text))
            elif name == "MIGRATION_COOLDOWN_SECONDS":
                result["MIGRATION_COOLDOWN_SECONDS"] = max(0, int(child.text))
            elif name in {
                "HOST_FAILURE_TOLERANCE",
                "FAILURE_DOMAIN_TOLERANCE",
                "MIN_HEALTHY_HOSTS",
                "MAX_FAILURE_SCENARIOS",
            }:
                result[name] = max(0, int(child.text))
            elif name == "MAX_GROUP_MIGRATIONS":
                result[name] = max(-1, int(child.text))
            elif name in {"CPU_RESERVE_PERCENT", "MEMORY_RESERVE_PERCENT"}:
                result[name] = max(0.0, min(99.0, float(child.text)))
            elif name in {
                "ENABLED",
                "FAILURE_DOMAIN_SPREAD",
                "REQUIRE_FAILURE_DOMAIN_LABELS",
                "COMBINED_FAILURE_MODES",
            }:
                result[name] = str(child.text).upper() == "YES"
        policy = next(
            (
                child.text
                for child in one_drs.children
                if child.qname.upper() == "POLICY"
            ),
            None,
        )
        predictive = next(
            (
                OptimizerParser._predictive_weight(child.text)
                for child in one_drs.children
                if child.qname.upper() == "PREDICTIVE"
            ),
            None,
        )
        weights = self._get_weights(one_drs)

        result |= {
            "POLICY": policy,
            "WEIGHTS": weights,
            "PREDICTIVE": predictive,
        }
        result.setdefault("BENEFIT_GATE_ENABLED", "NO")
        return result

    @staticmethod
    def _build_pci_devices_requirements(pci_list) -> list[PCIDeviceRequirement]:
        requirements = []
        for pci in pci_list or []:
            attrs = {child.qname.upper(): child.text for child in pci.children}
            requirements.append(
                PCIDeviceRequirement(
                    short_address=attrs.get("SHORT_ADDRESS", ""),
                    vendor_id=attrs.get("VENDOR", ""),
                    device_id=attrs.get("DEVICE", ""),
                    class_id=attrs.get("CLASS", ""),
                )
            )
        return requirements

    @staticmethod
    def _build_pci_devices(pci_list) -> list[PCIDevice]:
        return [
            PCIDevice(
                short_address=pci.short_address,
                vendor_id=pci.vendor,
                device_id=pci.device,
                class_id=pci.class_value,
                vm_id=pci.vmid,
            )
            for pci in pci_list
        ]

    def _map_vm_requirement_state(self, vm, requirement) -> VMState:
        # UNKNOWN is never a RUNNING observation. Native failed-host recovery
        # deliberately submits ACTIVE/UNKNOWN with RESCHED=1 to PLACE after
        # its separate fencing/ownership workflow. Model only that explicit
        # request as RESCHED; this parser grants no fencing or mutation rights.
        if not (
            type(vm.state) is int and vm.state == 3
            and type(vm.lcm_state) is int and vm.lcm_state == 16
            and type(getattr(vm, "resched", None)) is int and vm.resched == 1
            and str(self.mode).upper() == "PLACE"
        ):
            return self._map_vm_state(vm.state, vm.lcm_state)

        def refuse(reason):
            raise ValueError("unsupported native UNKNOWN recovery request: " + reason)

        history = getattr(getattr(vm, "history_records", None), "history", None)
        if not history:
            refuse("missing current placement history")
        seen = set()
        for item in history:
            if (type(item.seq) is not int or item.seq < 0
                    or type(item.oid) is not int or item.oid != vm.id
                    or item.seq in seen):
                refuse("ambiguous history generation or VM identity")
            seen.add(item.seq)
        current = max(history, key=lambda item: item.seq)
        if (type(current.hid) is not int or current.hid < 0
                or type(current.ds_id) is not int or current.ds_id < 0
                or type(current.etime) is not int or current.etime != 0
                or self._curr_alloc.get(vm.id) != current.hid):
            refuse("invalid or inconsistent current placement")
        datastore = self._system_shared_dstore_attrs.get(current.ds_id)
        if (self._used_shared_dstores.get(vm.id) != current.ds_id
                or vm.id in self._used_local_dstores
                or not datastore or datastore.get("TYPE") != "SYSTEM_DS"
                or datastore.get("SHARED") != "YES"
                or not isinstance(current.tm_mad, str)
                or current.tm_mad.upper() != datastore.get("TM_MAD")):
            refuse("original shared system datastore is not proven")
        candidates = getattr(getattr(requirement, "datastores", None), "id", None)
        if (not candidates or len(candidates) != 1
                or type(candidates[0]) is not int or candidates[0] != current.ds_id):
            refuse("recovery must retain the original system datastore")
        hosts = getattr(getattr(requirement, "hosts", None), "id", None)
        if (not hosts or any(type(h) is not int or h < 0 for h in hosts)
                or len(set(hosts)) != len(hosts) or current.hid in hosts):
            refuse("invalid destination set or source host is still eligible")
        return VMState.RESCHED

    @staticmethod
    def _map_vm_state(state: int, lcm_state: int) -> VMState:
        # Only stable native states supported by this scheduler may enter
        # planning. HOLD, SUSPENDED, transient LCM states and unknown values
        # must not acquire RUNNING semantics through a permissive fallback.
        if type(state) is not int or type(lcm_state) is not int:
            raise ValueError("unsupported or unstable native VM state: integer fields required")
        stable = {
            (1, 0): VMState.PENDING,
            (3, 3): VMState.RUNNING,
            (8, 0): VMState.POWEROFF,
        }
        mapped = stable.get((state, lcm_state))
        if mapped is None:
            raise ValueError(
                f"unsupported or unstable native VM state: STATE={state}, LCM_STATE={lcm_state}"
            )
        return mapped

    @staticmethod
    def _get_weights(one_drs):
        weight_map = {
            "CPU_USAGE_WEIGHT": "CPU_USAGE",
            "CPU_WEIGHT": "CPU",
            "MEMORY_WEIGHT": "MEMORY",
            "DISK_WEIGHT": "DISK",
            "NET_WEIGHT": "NET",
        }

        return {
            weight_map[child.qname.upper()]: OptimizerParser._sanity_check(
                float(child.text)
            )
            for child in one_drs.children
            if child.qname.upper() in weight_map
        }

    @staticmethod
    def _expand_local_dstore_hosts(
        local_dstore_hosts,
        local_dstore_attrs,
        host_cluster_ids,
    ):
        expanded: defaultdict[int, set[int]] = defaultdict(set)
        for dstore_id, host_ids in local_dstore_hosts.items():
            expanded[int(dstore_id)].update(int(host_id) for host_id in host_ids)

        for dstore_id, attrs in local_dstore_attrs.items():
            cluster_ids = {int(cluster_id) for cluster_id in attrs.get("CLUSTERS", [])}
            for host_id, cluster_id in host_cluster_ids.items():
                if int(cluster_id) in cluster_ids:
                    expanded[int(dstore_id)].add(int(host_id))

        return expanded

    @staticmethod
    def _build_current_placement(
        curr_alloc,
        used_local_dstores,
        used_shared_dstores,
        vm_reqs_dict,
    ) -> list[Allocation]:
        curr_placement: list[Allocation] = []
        for vm_id, host_id in curr_alloc.items():
            vm_req = vm_reqs_dict.get(vm_id)
            # A recreated VM can be PENDING while retaining historical host
            # records. That history is not a current allocation. Treating it
            # as one makes the PLACE mapper serialize a migrate action for a
            # PENDING VM, which OpenNebula correctly rejects.
            if vm_req is not None and vm_req.state is VMState.PENDING:
                continue

            if (dstore_id := used_local_dstores.get(vm_id)) is not None:
                alloc = Allocation(vm_id, host_id, dstore_id, "local")
            elif (dstore_id := used_shared_dstores.get(vm_id)) is not None:
                alloc = Allocation(vm_id, host_id, dstore_id, "shared")
            else:
                alloc = Allocation(vm_id, host_id)
            curr_placement.append(alloc)

        return curr_placement

    @staticmethod
    def _predictive_weight(value):
        try:
            weight = float(value)
        except (TypeError, ValueError, OverflowError) as error:
            raise ValueError("PREDICTIVE must be a finite weight from 0 to 1") from error
        if not math.isfinite(weight) or not 0 <= weight <= 1:
            raise ValueError("PREDICTIVE must be a finite weight from 0 to 1")
        return weight

    @staticmethod
    def _effective_predictive(cluster_config, default):
        predictive = cluster_config.get("PREDICTIVE")
        return OptimizerParser._predictive_weight(
            default if predictive is None else predictive
        )

    @staticmethod
    def _host_drs_healthy(state, drs_ready, *, qualified=False):
        # The qualified 7.4.1 native classifier emits MONITORED=2; state1
        # is commented out in that version. Retain older unbound fixture
        # behavior only; it cannot authorize a native reserve proof.
        return int(state) in ({2} if qualified else {1, 2}) and bool(drs_ready)

    @staticmethod
    def _production_vm(vm):
        if vm.user_template is None:
            return False
        tags = [item for item in vm.user_template.any_element
                if item.qname == "LAYERSENTRY_ENVIRONMENT"]
        if len(tags) > 1 or any(item.children or item.attributes for item in tags):
            raise ValueError("Ambiguous or nonscalar production tag on native VM")
        return len(tags) == 1 and tags[0].text == "production"

    @staticmethod
    def _vm_policy_scalar(vm, key):
        template=getattr(vm,"user_template",None)
        fields=[item for item in template.any_element
                if item.qname.rsplit("}",1)[-1].upper()==key] if template is not None else []
        if len(fields)>1 or any(item.qname!=key or getattr(item,"children",None)
                              or getattr(item,"attributes",None) for item in fields):
            raise ValueError("Ambiguous native VM policy scalar: "+key)
        return str(fields[0].text or "").strip().upper() if fields else ""

    @staticmethod
    def _vm_migration_blocked(vm):
        try:
            return OptimizerParser._vm_policy_scalar(vm,"ONEDRS_BLOCKED") not in {"","NO","FALSE","0"}
        except ValueError:
            return True

    @staticmethod
    def _vm_resilience_exempt(vm):
        # Exclusion from migration is not an exemption from capacity or
        # N+K protection. Only one explicit original YES marker opts out.
        return OptimizerParser._vm_policy_scalar(vm,"LAYERSENTRY_DRS_RESILIENCE_EXEMPT")=="YES"

    @staticmethod
    def _sanity_check(value):
        return max(0, min(1, value))

    def _find_datastores(self, vm_req) -> dict[str, Any]:
        # Finds datastore candidates according to the VM requirements.
        local_dstore_ids: defaultdict[int, list[int]] = defaultdict(list)
        shared_dstore_ids: list[int] = []

        local_dstore_hosts = self._system_local_dstore_hosts
        local_dstore_attrs = self._system_local_dstore_attrs
        shared_dstore_attrs = self._system_shared_dstore_attrs
        used_local_dstores = self._used_local_dstores
        used_shared_dstores = self._used_shared_dstores
        vm_id = int(vm_req.id)
        host_ids = set(vm_req.hosts.id)

        if (curr_dstore_id := used_local_dstores.get(vm_id)) is not None:
            # VM already allocated to a local datastore. Optimization requests
            # can omit datastore candidates for an already-running VM. When
            # that happens, retain the current migratable datastore as a valid
            # same-ID target instead of collapsing recovery reachability to
            # zero hosts.
            curr_dstore_attrs = local_dstore_attrs.get(curr_dstore_id) or {}
            candidate_dstore_ids = list(vm_req.datastores.id)
            if curr_dstore_attrs.get("DS_MIGRATE") and candidate_dstore_ids:
                dstore_ids = candidate_dstore_ids
            else:
                dstore_ids = [curr_dstore_id]

            for dstore_id in dstore_ids:
                if (
                    # The datastore is among the local datastores.
                    dstore_id in local_dstore_attrs
                    # There are hosts associated to the datastore.
                    and (match_host_ids := local_dstore_hosts.get(dstore_id))
                ):
                    for host_id in host_ids & match_host_ids:
                        local_dstore_ids[host_id].append(dstore_id)

        elif (curr_dstore_id := used_shared_dstores.get(vm_id)) is not None:
            # VM already allocated to a shared datastore. Preserve the current
            # datastore when the optimizer request omits candidate IDs.
            curr_dstore_attrs = shared_dstore_attrs.get(curr_dstore_id) or {}
            tm_mad = curr_dstore_attrs.get("TM_MAD")
            candidate_dstore_ids = list(vm_req.datastores.id)
            if curr_dstore_attrs.get("DS_MIGRATE") and candidate_dstore_ids:
                dstore_ids = candidate_dstore_ids
            else:
                dstore_ids = [curr_dstore_id]

            for dstore_id in dstore_ids:
                if (
                    # The datastore is among the shared datastores.
                    (attrs := shared_dstore_attrs.get(dstore_id)) is not None
                    # The datastore has the same driver.
                    and attrs.get("TM_MAD") == tm_mad
                ):
                    shared_dstore_ids.append(dstore_id)

        else:
            # VM not allocated to any datastore.
            for dstore_id in vm_req.datastores.id:
                if match_host_ids := local_dstore_hosts.get(dstore_id):
                    # Local datastore with the associated hosts.
                    for host_id in host_ids & match_host_ids:
                        local_dstore_ids[host_id].append(dstore_id)
                elif dstore_id in shared_dstore_attrs:
                    # Shared datastore.
                    shared_dstore_ids.append(dstore_id)

        return {
            "local_dstore_ids": dict(local_dstore_ids),
            "shared_dstore_ids": shared_dstore_ids
        }

    def _build_vm_storage(self, vm, vm_req):
        sys_storage: dict[int, DStoreRequirement] = {}
        img_storage: dict[int, int] = {}

        sys_size = 0
        volatiles = {"SWAP", "FS"}
        for attr in vm.template.disk:
            disk = {e.qname.upper(): e.text for e in attr.any_element}

            if not disk:
                continue

            size_ = disk.get("SIZE")
            if size_ is None:
                continue
            size = int(size_)

            snapshoot_size = disk.get("DISK_SNAPSHOT_TOTAL_SIZE")
            if snapshoot_size is not None:
                size += int(snapshoot_size)

            if disk.get("TYPE", "").upper() in volatiles:
                # Is volatile.
                sys_size += size
            else:
                dstore_id_ = disk.get("DATASTORE_ID")
                if dstore_id_ is None:
                    continue
                dstore_id = int(dstore_id_)

                img_storage.setdefault(dstore_id, 0)

                clone = disk.get("CLONE")
                if clone is None:
                    continue

                if clone.upper() == "YES":
                    st = disk.get("CLONE_TARGET")
                else:
                    st = disk.get("LN_TARGET")
                if st is not None:
                    st = st.upper()

                if st == "SELF":
                    img_storage[dstore_id] += size
                elif st == "SYSTEM":
                    sys_size += size

        memory = int(vm.template.memory)
        factor = self.config["MEMORY_SYSTEM_DS_SCALE"]
        if memory > 0 and factor >= 0:
            sys_size += int(memory * factor)

        kwa = self._find_datastores(vm_req)
        req = DStoreRequirement(id=0, vm_id=int(vm.id), size=sys_size, **kwa)
        sys_storage = {0: req}
        if self.mode.upper() != "PLACE":
            img_storage.clear()

        return sys_storage, img_storage

    def _build_disk_capacity(self, host):
        dstores = host.host_share.datastores
        used = dstores.used_disk
        free = dstores.free_disk
        return {0: Capacity(total=free + used, usage=used)}

    def _build_used_dstores(self, vm):
        if vm_hist := vm.history_records.history:
            last_rec = max(vm_hist, key=lambda item: item.seq)
            # NOTE: We can take this from the current placement.
            ds_id = last_rec.ds_id
            # Host DS
            all_shared, _, host_ds = self.get_ds_map()
            if ds_id in host_ds.keys():
                # NOTE: These are host disks, not datastores.
                self.used_local_dstores[vm.id, 0] = 0
            # Shared system ds or image ds
            elif ds_id in all_shared:
                self.used_shared_dstores[vm.id, 0] = ds_id

    def get_ds_map(self) -> tuple[set[int], set[int], dict[int, list[int]]]:
        # NOTE: Retuned items:
        # [0]: `set` of the IDs of shared system datastores
        # [1]: `set` of the IDs of image datastores
        # [2]: `dict` of the IDs of shared local datastores (keys) and
        #      `list` of the IDs of the corresponding hosts (values)
        shared_ds, image_ds = set(), set()
        for ds in self.scheduler_driver_action.datastore_pool.datastore:
            ds_attrs = {
                child.qname.upper(): child.text.upper()
                for child in ds.template.children
            }
            if ds_attrs.get("TYPE") == "IMAGE_DS":
                image_ds.add(int(ds.id))
            elif ds_attrs.get("SHARED") == "YES":
                shared_ds.add(int(ds.id))
        host_ds_dict: defaultdict[int, list[int]] = defaultdict(list)
        for host in self.scheduler_driver_action.host_pool.host:
            host_id = int(host.id)
            for host_ds in host.host_share.datastores.ds:
                host_ds_dict[int(host_ds.id)].append(host_id)
        return shared_ds, image_ds, dict(host_ds_dict)

    def get_system_ds(self, host_id):
        host = next(
            (h for h in self.scheduler_driver_action.host_pool.host if h.id == host_id),
            None,
        )
        if not host:
            return None
        for ds in self.scheduler_driver_action.datastore_pool.datastore:
            ds_attrs = {
                child.qname.upper(): child.text.upper()
                for child in ds.template.children
            }
            if (
                ds_attrs.get("TYPE") == "SYSTEM_DS"
                and host.cluster_id in ds.clusters.id
            ):
                return int(ds.id)
        return None

    def _apply_predictive_adjustment(
        self, current: float, forecast: float = None
    ) -> float:
        # A forecast is optional advice. A malformed forecast must never
        # contaminate capacity arithmetic, and cannot repair a bad measurement.
        try:
            current = float(current)
        except (TypeError, ValueError, OverflowError) as error:
            raise ValueError("Invalid measured resource usage") from error
        if not math.isfinite(current) or current < 0:
            raise ValueError("Invalid measured resource usage")
        predictive = self._predictive_weight(self.config.get("PREDICTIVE", 0))
        if predictive == 0:
            return current
        try:
            forecast = float(forecast)
        except (TypeError, ValueError, OverflowError):
            return current
        if not math.isfinite(forecast) or forecast <= 0:
            return current
        return current * (1 - predictive) + forecast * predictive

    def _normalize_weights(self, cluster_config):
        keys = ["CPU_USAGE", "CPU", "MEMORY", "DISK", "NET"]
        provided = {
            k: OptimizerParser._sanity_check(cluster_config[k])
            for k in keys
            if k in cluster_config
        }
        if not 0 < sum(provided.values()) <= 1:
            provided = self.DEFAULT_CONFIG[self.mode.upper()]["WEIGHTS"].copy()
        result = {}
        for key, weight in provided.items():
            lower_key = key.lower()
            if key == "CPU":
                new_key = f"{lower_key}_ratio"
            elif key in ["DISK", "NET"]:
                new_key = f"{lower_key}_usage"
            else:
                new_key = lower_key
            result[f"{new_key}_balance"] = weight
        return result

    def _get_cluster_placement(self):
        cluster_placement = {}
        for host in self.scheduler_driver_action.host_pool.host:
            cluster_placement.setdefault(host.cluster_id, set()).update(
                set(host.vms.id)
            )
        return cluster_placement

    def _build_disk_io_capacity(self, host) -> float:
        cluster_placement = self._get_cluster_placement()
        if host.cluster_id not in cluster_placement:
            return 0.0

        disk_io = sum(
            float(vm.monitoring.diskrdbytes_bw or 0)
            + float(vm.monitoring.diskwrbytes_bw or 0)
            for vm in self.scheduler_driver_action.vm_pool.vm
            if str(vm.id) in map(str, cluster_placement[host.cluster_id])
        )
        return disk_io

    def _build_net_capacity(self, host) -> float:
        cluster_placement = self._get_cluster_placement()
        if host.cluster_id not in cluster_placement:
            return 0.0

        net = sum(
            float(vm.monitoring.nettx_bw or 0) + float(vm.monitoring.netrx_bw or 0)
            for vm in self.scheduler_driver_action.vm_pool.vm
            if str(vm.id) in map(str, cluster_placement[host.cluster_id])
        )
        return net

