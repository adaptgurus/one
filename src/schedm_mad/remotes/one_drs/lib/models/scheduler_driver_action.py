from dataclasses import dataclass, field
from typing import Optional

from lib.models.cluster_pool import ClusterPool
from lib.models.datastore_pool import DatastorePool
from lib.models.host_pool import HostPool
from lib.models.requirements import Requirements
from lib.models.native_eligibility import NativeEligibility
from lib.models.fenced_recovery import FencedRecovery
from lib.models.vm_group_pool import VmGroupPool
from lib.models.vm_pool_extended import VmPool
from lib.models.vnet_pool_extended import VnetPool


@dataclass
class SchedulerDriverAction:
    class Meta:
        name = "SCHEDULER_DRIVER_ACTION"

    vm_pool: Optional[VmPool] = field(
        default=None,
        metadata={
            "name": "VM_POOL",
            "type": "Element",
            "required": True,
        },
    )
    host_pool: Optional[HostPool] = field(
        default=None,
        metadata={
            "name": "HOST_POOL",
            "type": "Element",
            "required": True,
        },
    )
    datastore_pool: Optional[DatastorePool] = field(
        default=None,
        metadata={
            "name": "DATASTORE_POOL",
            "type": "Element",
            "required": True,
        },
    )
    vnet_pool: Optional[VnetPool] = field(
        default=None,
        metadata={
            "name": "VNET_POOL",
            "type": "Element",
            "required": True,
        },
    )
    vm_group_pool: Optional[VmGroupPool] = field(
        default=None,
        metadata={
            "name": "VM_GROUP_POOL",
            "type": "Element",
            "required": True,
        },
    )
    cluster_pool: Optional[ClusterPool] = field(
        default=None,
        metadata={
            "name": "CLUSTER_POOL",
            "type": "Element",
            "required": True,
        },
    )
    requirements: Optional[Requirements] = field(
        default=None,
        metadata={
            "name": "REQUIREMENTS",
            "type": "Element",
            "required": True,
        },
    )

    one_drs_eligibility: Optional[NativeEligibility] = field(
        default=None,
        metadata={"name": "ONE_DRS_ELIGIBILITY", "type": "Element"},
    )

    one_drs_fenced_recovery: Optional[FencedRecovery] = field(
        default=None, metadata={"name": "ONE_DRS_FENCED_RECOVERY", "type": "Element"},
    )

    one_drs_request: Optional["SchedulerDriverAction.OneDrsRequest"] = field(
        default=None, metadata={"name": "ONE_DRS_REQUEST", "type": "Element"},
    )

    @dataclass
    class OneDrsRequest:
        nonce: Optional[str] = field(default=None, metadata={"name": "NONCE", "type": "Element"})
        cluster_id: Optional[int] = field(default=None, metadata={"name": "CLUSTER_ID", "type": "Element"})
        template_sha256: Optional[str] = field(default=None, metadata={"name": "TEMPLATE_SHA256", "type": "Element"})
