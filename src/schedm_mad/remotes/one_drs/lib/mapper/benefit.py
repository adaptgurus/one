"""Bounded expected-benefit phases of the existing native OneDRS ILP model.

This module owns no provider operation or alternative placement algorithm. Every
returned placement is a solution of the same native constraints. Input mappings
below are internal parser observations, never release/approval receipts.
"""
from copy import copy, deepcopy
from decimal import Decimal, InvalidOperation
from fractions import Fraction
import math
import re
import time

from pulp import (LpAffineExpression, LpMinimize, LpStatus, LpStatusInfeasible,
                  LpStatusOptimal, LpSolutionOptimal, lpSum, value)

from .model import VMState


FIELDS = ("BENEFIT_GATE_ENABLED", "BALANCE_MIN_IMPROVEMENT",
          "PACK_MIN_HOST_REDUCTION", "METRICS_MAX_AGE_SECONDS")


def _positive_integer(raw, name):
    if isinstance(raw, bool):
        raise ValueError(name + " requires a positive integer")
    text = str(raw)
    if (not text.isascii() or not text.isdecimal() or text.startswith("0")
            or len(text) > 10 or not 1 <= int(text) <= 2147483647):
        raise ValueError(name + " requires a canonical integer 1..2147483647")
    return int(text)


def parse_policy(fields):
    """Validate present values; an enabled policy needs every explicit bound."""
    if fields is None:
        return None
    if not isinstance(fields, dict):
        raise ValueError("Native benefit policy must be a mapping")
    raw = fields.get("BENEFIT_GATE_ENABLED", "NO")
    if raw is True or isinstance(raw, str) and raw.upper() == "YES":
        enabled = True
    elif raw is False or isinstance(raw, str) and raw.upper() == "NO":
        enabled = False
    else:
        raise ValueError("BENEFIT_GATE_ENABLED requires YES or NO")
    result = {"BENEFIT_GATE_ENABLED": enabled}
    for name in FIELDS[1:]:
        if name not in fields:
            if enabled:
                raise ValueError("Enabled native benefit gate requires " + name)
            continue
        raw = fields[name]
        if raw is None:
            raise ValueError(name + " cannot be null")
        if name == "BALANCE_MIN_IMPROVEMENT":
            if isinstance(raw, bool):
                raise ValueError(name + " requires a finite decimal in (0,1]")
            try:
                text = str(raw).strip()
                if len(text) > 128 or isinstance(raw, str) and not re.fullmatch(r"[0-9]+(?:\.[0-9]+)?", text):
                    raise ValueError(name + " requires native decimal scalar syntax")
                number = Decimal(text)
            except (InvalidOperation, TypeError, ValueError) as error:
                raise ValueError(name + " requires a finite decimal") from error
            if (not number.is_finite() or not 0 < number <= 1
                    or not math.isfinite(float(number)) or float(number) <= 0):
                raise ValueError(name + " requires a finite decimal in (0,1]")
            result[name] = format(number, "f")
            if len(result[name]) > 128:
                raise ValueError(name + " exceeds the native scalar bound")
        else:
            result[name] = _positive_integer(raw, name)
    return result if enabled else None


def _fraction(number):
    if isinstance(number, bool):
        raise ValueError("Native model coefficient is not numeric")
    if isinstance(number, int):
        return Fraction(number)
    number = float(number)
    if not math.isfinite(number):
        raise ValueError("Native model coefficient is not finite")
    # Preserve the actual native model coefficient, not a rounded solver score.
    return Fraction.from_float(number)


def _binary(variable):
    number = value(variable)
    if number is None or not math.isfinite(float(number)):
        raise ValueError("Native solver did not provide a finite allocation")
    rounded = round(number)
    if rounded not in (0, 1) or abs(number - rounded) > 1e-6:
        raise ValueError("Native solver allocation is not binary")
    return rounded


def _exact_expression(expression):
    if not isinstance(expression, LpAffineExpression):
        return _fraction(expression)
    result = _fraction(expression.constant)
    for variable, coefficient in expression.items():
        if not coefficient:
            continue
        result += _fraction(coefficient) * _binary(variable)
    return result


def _number(number):
    return {"numerator": str(number.numerator), "denominator": str(number.denominator),
            "decimal": str(Decimal(number.numerator) / Decimal(number.denominator))}


class NativeBenefitGate:
    """Execute bounded phases on one already-constructed native model."""

    def __init__(self, optimizer):
        self.o = optimizer
        self.model = optimizer._model
        self.policy = optimizer._benefit_policy
        observed = optimizer._benefit_inputs
        if not isinstance(observed, dict):
            raise ValueError("Native benefit observations are unavailable")
        for name in ("hard_input_available", "objective_available", "cooldown_available"):
            if type(observed.get(name)) is not bool:
                raise ValueError("Native benefit observation is unavailable: " + name)
        if (type(observed.get("decision_unix_seconds")) is not int
                or observed["decision_unix_seconds"] <= 0
                or not isinstance(observed.get("unavailable_reasons"), list)
                or any(not isinstance(item, str) for item in observed["unavailable_reasons"])):
            raise ValueError("Native benefit observation identities are unavailable")
        if not observed["hard_input_available"]:
            raise ValueError("Native benefit hard capacity/host observations are unavailable")
        self.available = observed["objective_available"] and observed["cooldown_available"]
        self.native_objective = self.model.objective.copy()
        self.phases = []
        self.pending_pins = []
        self.baseline_pins = []
        self.cooldown_pins = []
        self.baseline = None
        self.record = {
            "version": 1, "enabled": True, "policy": deepcopy(self.policy),
            "inputs": deepcopy(observed), "phases": self.phases,
            "primary_comparison_available": self.available,
            "baseline_primary": None, "proposal_primary": None,
            "expected_benefit": None, "reason": "UNAVAILABLE",
            "production_qualification_claimed": False,
            "native_acceptance_claimed": False,
        }
        optimizer._benefit_decision = self.record
        limit = getattr(optimizer._solver, "timeLimit", None)
        if (isinstance(limit, bool) or not isinstance(limit, (int, float))
                or not math.isfinite(limit) or limit <= 0):
            raise ValueError("Native benefit phases require the existing finite solver budget")
        self.deadline = time.monotonic() + limit
        self.record["total_solver_budget_seconds"] = limit
        resident = {vid for vid, req in optimizer._vm_reqs.items()
                    if req.state is not VMState.PENDING}
        if set(optimizer._curr_placement) != resident:
            raise ValueError("Native benefit baseline lacks exact resident placement identities")
        for vid in resident:
            req, alloc = optimizer._vm_reqs[vid], optimizer._curr_placement[vid]
            if (type(alloc.host_id) is not int or alloc.host_id < 0
                    or alloc.vm_id != vid or alloc.nics):
                raise ValueError("Native resident allocation identity is unsupported")
            if req.storage and (set(req.storage) != {0} or alloc.dstore_type not in {"local", "shared"}
                                or type(alloc.dstore_id) is not int or alloc.dstore_id < 0):
                raise ValueError("Native resident system datastore identity is unavailable")
        if (not isinstance(optimizer._criteria, dict) and optimizer._criteria != "pack"):
            raise ValueError("Native benefit gate supports Balance and Pack objectives only")
        if not set(optimizer._cooldown_vm_ids) <= resident:
            raise ValueError("Native cooldown identity is outside current resident scope")

    def _solve(self, name, objective, *, allow_infeasible=False):
        remaining = self.deadline - time.monotonic()
        if remaining <= 0:
            raise ValueError("Native benefit solver budget expired")
        solver = copy(self.o._solver)
        solver.timeLimit = remaining
        self.model.sense = LpMinimize
        self.model.setObjective(objective)
        started = time.monotonic()
        self.model.solve(solver=solver)
        phase = {"name": name, "status": LpStatus[self.model.status],
                 "solution_status": self.model.sol_status,
                 "elapsed_seconds": time.monotonic() - started,
                 "remaining_budget_before_seconds": remaining}
        self.phases.append(phase)
        if self.model.status == LpStatusInfeasible and allow_infeasible:
            return False
        if (self.model.status != LpStatusOptimal or self.model.sol_status != LpSolutionOptimal
                or time.monotonic() > self.deadline):
            raise ValueError("Native benefit phase lacks a proven optimum: " + name)
        phase["objective"] = value(self.model.objective)
        return True

    def _pin(self, variable, wanted, name, target):
        constraint = LpAffineExpression(variable) == wanted
        self.model.addConstraint(constraint, name=name)
        target.append((name, constraint))

    def _remove(self, pins):
        for name, unused in pins:
            del self.model.constraints[name]

    def _snapshot(self):
        return {
            "variables": [(var, var.varValue, var.dj) for var in self.model.variables()],
            "constraints": {name: (constraint.pi, constraint.slack)
                            for name, constraint in self.model.constraints.items()},
            "status": self.model.status, "solution_status": self.model.sol_status,
        }

    def _restore_baseline(self):
        self._remove(self.cooldown_pins)
        for name, constraint in self.baseline_pins:
            self.model.addConstraint(constraint, name=name)
        self.model.setObjective(self.native_objective)
        for var, number, reduced_cost in self.baseline["variables"]:
            var.varValue, var.dj = number, reduced_cost
        for name, (dual, slack) in self.baseline["constraints"].items():
            self.model.constraints[name].pi = dual
            self.model.constraints[name].slack = slack
        self.model.status = self.baseline["status"]
        self.model.sol_status = self.baseline["solution_status"]

    def _primary(self):
        if self.o._criteria == "pack":
            used = {hid for (vid, hid), variable in self.o._x_next.items()
                    if _binary(variable)}
            return Fraction(len(used))
        total = Fraction(0)
        for metric, unused in self.o._criteria.items():
            variable = self.o._balance[metric]
            coefficient = self.o._benefit_primary.get(variable, 0)
            if not coefficient:
                continue
            loads = self.o._benefit_loads.get(metric)
            if loads is None:
                raise ValueError("Native primary load expression is unavailable")
            total += _fraction(coefficient) * max(
                [Fraction(0)] + [_exact_expression(item) for item in loads])
        return total

    def _pin_current(self):
        for vid, alloc in sorted(self.o._curr_placement.items()):
            self._pin(self.o._x_next.get((vid, alloc.host_id), 0), 1,
                      "benefit_current_host_" + str(vid), self.baseline_pins)
            if self.o._vm_reqs[vid].storage:
                if alloc.dstore_type == "shared":
                    variable = self.o._xs_next_shared.get((vid, 0, alloc.dstore_id), 0)
                else:
                    variable = self.o._xs_next_local.get((vid, 0, alloc.host_id, alloc.dstore_id), 0)
                self._pin(variable, 1, "benefit_current_datastore_" + str(vid), self.baseline_pins)

    def _repair(self):
        held_moves = lpSum(self.o._n_migr.get(vid, 0) for vid in self.o._cooldown_vm_ids)
        self._solve("MINIMUM_COOLDOWN_VIOLATIONS", held_moves)
        minimum_held = _exact_expression(held_moves)
        if minimum_held.denominator != 1:
            raise ValueError("Native cooldown repair minimum is not integral")
        self._pin(held_moves, int(minimum_held), "benefit_minimum_cooldown_violations", [])
        moves = lpSum(self.o._n_migr.values()) + lpSum(self.o._ns_migr.values())
        self._solve("MINIMUM_REPAIR_MIGRATIONS", moves)
        minimum_moves = _exact_expression(moves)
        if minimum_moves.denominator != 1 or minimum_moves < 1:
            raise ValueError("Native repair lacks a positive integral migration minimum")
        self._pin(moves, int(minimum_moves), "benefit_minimum_repair_migrations", [])
        if self.available:
            self._solve("REPAIR_NATIVE_OBJECTIVE_TIE_BREAK", self.native_objective)
        self.record.update(reason="HARD_PLACEMENT_REPAIR",
                           minimum_cooldown_violations=int(minimum_held),
                           minimum_repair_migrations=int(minimum_moves),
                           repair_preserves_native_pending_admission=bool(
                               self.record["native_admitted_pending_vm_ids"]),
                           repair_cause_scope="CURRENT_HARD_MODEL_AND_RETAINED_NATIVE_PENDING_ADMISSION",
                           physical_fault_claimed=False)
        self.record["moved_during_cooldown"] = sorted(
            vid for vid in self.o._cooldown_vm_ids
            if _exact_expression(self.o._n_migr.get(vid, 0)))

    def run(self):
        # Preserve exactly the existing native proposal's pending-admission
        # identities. Subsequent phases may choose their destinations, using
        # the same native constraints, but may not substitute admitted VMs.
        self._solve("NATIVE_PROPOSAL", self.native_objective)
        admitted = []
        for vid, req in sorted(self.o._vm_reqs.items()):
            waiting = _binary(self.o._x_pend[vid, -1])
            if req.state is VMState.PENDING:
                self._pin(self.o._x_pend[vid, -1], waiting,
                          "benefit_pending_identity_" + str(vid), self.pending_pins)
                if not waiting:
                    admitted.append(vid)
            elif waiting:
                raise ValueError("Native proposal cannot drop an existing resident")
        self.record["native_admitted_pending_vm_ids"] = admitted
        self._pin_current()
        feasible = self._solve("CURRENT_PLACEMENT_BASELINE", self.native_objective,
                               allow_infeasible=True)
        self.record["current_baseline_feasible"] = feasible
        if feasible:
            self.baseline = self._snapshot()
            baseline_score = self._primary() if self.available else None
        self._remove(self.baseline_pins)
        if not feasible:
            self._repair()
            return
        for vid in sorted(self.o._cooldown_vm_ids):
            current = self.o._curr_placement[vid].host_id
            self._pin(self.o._x_next.get((vid, current), 0), 1,
                      "benefit_cooldown_host_" + str(vid), self.cooldown_pins)
        self._solve("COOLDOWN_CONSTRAINED_PROPOSAL", self.native_objective)
        if not self.available:
            self._restore_baseline()
            self.record["reason"] = "HOLD_QUALITY_INPUT_UNAVAILABLE"
            return
        proposed_score = self._primary()
        benefit = baseline_score - proposed_score
        threshold = (Fraction(self.policy["PACK_MIN_HOST_REDUCTION"])
                     if self.o._criteria == "pack" else
                     Fraction(Decimal(self.policy["BALANCE_MIN_IMPROVEMENT"])))
        self.record.update(baseline_primary=_number(baseline_score),
                           proposal_primary=_number(proposed_score),
                           expected_benefit=_number(benefit), threshold=_number(threshold),
                           units=("USED_HOST_REDUCTION" if self.o._criteria == "pack"
                                  else "ABSOLUTE_WEIGHTED_PEAK_LOAD"),
                           comparison="EXACT_MODEL_COEFFICIENTS_NO_POSITIVE_TOLERANCE")
        if benefit > 0 and benefit >= threshold:
            self.record["reason"] = "BENEFIT_THRESHOLD_MET"
        else:
            self._restore_baseline()
            self.record["reason"] = "HOLD_BELOW_BENEFIT_THRESHOLD"
