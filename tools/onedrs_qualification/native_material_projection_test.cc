#include "OneDRSMaterial.h"
#include "OneDRSMoveCompletion.h"
#include "OneDRSAdmission.h"
#include "Plan.h"
#include "NebulaUtil.h"
#include <cstdlib>
#include <iostream>
#include <stdexcept>

namespace
{
int checks = 0;
void check(bool value, const char* label)
{
    if (!value) throw std::runtime_error(label);
    ++checks;
    std::cout << "PASS " << label << '\n';
}
std::string projection(const std::string& table, const std::string& body)
{
    std::string value, error;
    if (!one_drs_material::project(table, body, value, error)) throw std::runtime_error(error);
    return value;
}
std::string change(std::string value, const std::string& from, const std::string& to)
{
    auto at = value.find(from);
    if (at == std::string::npos) throw std::runtime_error("fixture field missing");
    value.replace(at, from.size(), to);
    return value;
}
class ObservedHost: public ObjectXML
{
public:
    explicit ObservedHost(const std::string& body): ObjectXML(body)
    {
        // Exact Host::Host paths from the qualified native vendor source.
        paths = {"/HOST/TEMPLATE/", "/HOST/HOST_SHARE/", "/HOST/HOST_SHARE/DATASTORES/",
                 "/HOST/MONITORING/CAPACITY/", "/HOST/MONITORING/SYSTEM/", "/HOST/", "/HOST/CLUSTER_TEMPLATE/"};
    }
};
}
int main()
{
    try
    {
        {
            one_drs_admission::MutationScope uninitialized;
            check(!uninitialized.ready(), "default native mutation guard fails closed before startup enable");
            uninitialized.finish(-1);
        }
        const std::string host = "<HOST><ID>7</ID><STATE>2</STATE><PREV_STATE>2</PREV_STATE><CLUSTER_ID>4</CLUSTER_ID>"
            "<HOST_SHARE><CPU_USAGE>100</CPU_USAGE><MEM_USAGE>131072</MEM_USAGE><MAX_CPU>400</MAX_CPU><MAX_MEM>8388608</MAX_MEM>"
            "<RUNNING_VMS>1</RUNNING_VMS></HOST_SHARE><VMS><ID>9</ID></VMS><TEMPLATE><DRS_READY>YES</DRS_READY>"
            "<LAYERSENTRY_RACK>rack-a</LAYERSENTRY_RACK><ID>99</ID><ERROR>old</ERROR></TEMPLATE>"
            "<MONITORING><TIMESTAMP>10</TIMESTAMP><CAPACITY><FREE_CPU>200</FREE_CPU></CAPACITY></MONITORING></HOST>";
        const auto initial = projection("host_pool", host);
        check(initial == projection("host_pool", change(host, "<TIMESTAMP>10", "<TIMESTAMP>20")), "fresh monitoring timestamp is nonmaterial");
        check(initial == projection("host_pool", change(host, "<FREE_CPU>200", "<FREE_CPU>1")), "soft monitoring usage is nonmaterial");
        check(initial == projection("host_pool", change(host, "<ERROR>old", "<ERROR>new")), "host log metadata is nonmaterial");
        check(initial != projection("host_pool", change(host, "<CPU_USAGE>100", "<CPU_USAGE>200")), "allocated CPU is material");
        check(initial != projection("host_pool", change(host, "<MAX_MEM>8388608", "<MAX_MEM>4194304")), "physical usable capacity is material");
        check(initial != projection("host_pool", change(host, "<STATE>2", "<STATE>3")), "health loss is material");
        check(initial != projection("host_pool", change(host, "<STATE>2", "<STATE>1")), "unknown vendor state is never normalized as healthy");
        check(initial != projection("host_pool", change(host, "<DRS_READY>YES", "<DRS_READY>NO")), "readiness loss is material");
        check(initial != projection("host_pool", change(host, "rack-a", "rack-b")), "owned failure domain is material");
        check(initial != projection("host_pool", change(host, "<VMS><ID>9", "<VMS><ID>10")), "native host membership is material");
        // R27: exercise the same pure canonical-evidence validators used by
        // native terminal reconciliation, not a second test implementation.
        std::string evidence;
        using one_drs_move_completion::history_row;
        using one_drs_move_completion::host_row;
        check(host_row(host, 7, 4, 9, true, 100, 131072, evidence) &&
              evidence == initial, "settled target retains original VM and capacity");
        check(!host_row(host, 7, 4, 9, false, 100, 131072, evidence) && evidence.empty(),
              "source still owning VM blocks terminal settlement");
        check(host_row(change(host, "<VMS><ID>9</ID></VMS>", "<VMS/>"),
                       7, 4, 9, false, 100, 131072, evidence),
              "original source with no VM membership is accepted");
        check(!host_row(change(host, "<VMS><ID>9</ID></VMS>", "<VMS><ID>9</ID><ID>9</ID></VMS>"),
                        7, 4, 9, true, 100, 131072, evidence),
              "duplicate host membership is not terminal evidence");
        check(!host_row(change(host, "<VMS><ID>9</ID></VMS>", "<VMS><ID>9x</ID></VMS>"),
                        7, 4, 9, true, 100, 131072, evidence),
              "noncanonical membership is not terminal evidence");
        check(!host_row(change(host, "<MEM_USAGE>131072", "<MEM_USAGE>131071"),
                        7, 4, 9, true, 100, 131072, evidence),
              "insufficient target accounting blocks settlement");
        check(!host_row(change(host, "<CLUSTER_ID>4", "<CLUSTER_ID>5"),
                        7, 4, 9, true, 100, 131072, evidence),
              "changed host cluster blocks settlement");
        const std::string predecessor = "<HISTORY><OID>9</OID><SEQ>2</SEQ><HID>7</HID>"
            "<CID>4</CID><DS_ID>100</DS_ID><STIME>100</STIME><ETIME>200</ETIME></HISTORY>";
        const std::string successor = "<HISTORY><OID>9</OID><SEQ>3</SEQ><HID>8</HID>"
            "<CID>4</CID><DS_ID>100</DS_ID><STIME>200</STIME><ETIME>0</ETIME></HISTORY>";
        check(history_row(predecessor, predecessor, 9, 2, 7, 4, 100, true, evidence),
              "exact closed predecessor is canonical");
        check(history_row(successor, successor, 9, 3, 8, 4, 100, false, evidence),
              "exact open successor is canonical");
        const auto still_open = change(predecessor, "<ETIME>200", "<ETIME>0");
        check(!history_row(still_open, still_open, 9, 2, 7, 4, 100, true, evidence),
              "unclosed original source is refused even when copies agree");
        const auto already_closed = change(successor, "<ETIME>0", "<ETIME>201");
        check(!history_row(already_closed, already_closed, 9, 3, 8, 4, 100, false, evidence),
              "closed destination is refused even when copies agree");
        check(!history_row("", predecessor, 9, 2, 7, 4, 100, true, evidence),
              "missing independently persisted History is refused");
        check(!history_row(change(successor, "<SEQ>3", "<SEQ>4"), successor,
                           9, 3, 8, 4, 100, false, evidence),
              "persisted and in-memory successor mismatch is refused");
        const auto wrong_host = change(successor, "<HID>8", "<HID>10");
        check(!history_row(wrong_host, wrong_host, 9, 3, 8, 4, 100, false, evidence),
              "wrong successor host is refused even when copies agree");

        // R36: positive rollback capacity must refer to the exact current
        // VM incarnation and both independently stored History records.
        using one_drs_move_completion::source_restore_history;
        using one_drs_move_completion::source_restore_vm;
        const auto pending_target = change(successor, "<STIME>200", "<STIME>0");
        check(source_restore_history(pending_target, pending_target, 9, 3, 8, 4, 100, false),
              "original pre-driver target may have zero start time");
        check(!source_restore_history(pending_target, pending_target, 9, 3, 8, 4, 100, true),
              "source history requires an original start time");
        check(source_restore_history(predecessor, predecessor, 9, 2, 7, 4, 100, true),
              "closed original source history agrees with locked record");
        check(!source_restore_history(change(predecessor, "<SEQ>2", "<SEQ>1"), predecessor,
                                     9, 2, 7, 4, 100, true),
              "changed independently stored source sequence is refused");
        check(!source_restore_history(change(successor, "<CID>4", "<CID>5"), successor,
                                     9, 3, 8, 4, 100, false),
              "changed independently stored target cluster is refused");
        const auto pending_history = change(pending_target, "</HISTORY>",
            "<ENFORCED_ADMISSION_CANCELING>0</ENFORCED_ADMISSION_CANCELING>"
            "<ONE_DRS_SHARED_NOP_CANCELLATION>0</ONE_DRS_SHARED_NOP_CANCELLATION></HISTORY>");
        const auto canceling_history = change(pending_history,
            "<ENFORCED_ADMISSION_CANCELING>0", "<ENFORCED_ADMISSION_CANCELING>1");
        const auto restore_vm = [](const std::string& h)
        {
            return "<VM><ID>9</ID><STIME>1234</STIME><DEPLOY_ID>one-9</DEPLOY_ID>"
                "<STATE>3</STATE><TEMPLATE><CPU>1</CPU><MEMORY>128</MEMORY></TEMPLATE>"
                "<HISTORY_RECORDS>" + h + "</HISTORY_RECORDS></VM>";
        };
        check(source_restore_vm(restore_vm(pending_history), restore_vm(canceling_history),
                               9, 1234, 3, 8, 4, 100),
              "only the independently published forward cancellation marker may lag");
        const auto shared_cancel = change(canceling_history,
            "<ONE_DRS_SHARED_NOP_CANCELLATION>0", "<ONE_DRS_SHARED_NOP_CANCELLATION>1");
        check(source_restore_vm(restore_vm(pending_history), restore_vm(shared_cancel),
                               9, 1234, 3, 8, 4, 100),
              "original shared cancellation marker may lag with its cancellation marker");
        check(!source_restore_vm(restore_vm(canceling_history), restore_vm(pending_history),
                                9, 1234, 3, 8, 4, 100),
              "cancellation marker cannot be rolled back by stale VM observation");
        check(!source_restore_vm(restore_vm(pending_history),
            change(restore_vm(canceling_history), "<CPU>1", "<CPU>2"), 9, 1234, 3, 8, 4, 100),
              "changed VM demand cannot authorize original capacity");
        check(!source_restore_vm(restore_vm(pending_history),
            change(restore_vm(canceling_history), "one-9", "one-10"), 9, 1234, 3, 8, 4, 100),
              "changed deployment identity cannot authorize original capacity");
        check(!source_restore_vm(restore_vm(pending_history),
            change(restore_vm(canceling_history), "<STIME>1234", "<STIME>1235"), 9, 1234, 3, 8, 4, 100),
              "changed original VM incarnation cannot authorize capacity");
        check(source_restore_vm(restore_vm(pending_history),
            restore_vm(change(pending_history, "<ETIME>0", "<ETIME>210")), 9, 1234, 3, 8, 4, 100),
              "newly closed independent History may precede embedded VM publication");
        check(!source_restore_vm(restore_vm(change(pending_history, "<ETIME>0", "<ETIME>210")),
            restore_vm(change(pending_history, "<ETIME>0", "<ETIME>220")), 9, 1234, 3, 8, 4, 100),
              "an already closed original History time cannot be rewritten");

        // R31: a split terminal marker is only recoverable if all other
        // persisted material matches the original source restoration.
        const auto cleanup_history = change(successor, "</HISTORY>",
            "<ONE_DRS_CLEANUP_NONCE>original</ONE_DRS_CLEANUP_NONCE>"
            "<ONE_DRS_CLEANUP_OWNER>leader</ONE_DRS_CLEANUP_OWNER>"
            "<ONE_DRS_CLEANUP_PENDING>1</ONE_DRS_CLEANUP_PENDING></HISTORY>");
        const auto retired_history = change(cleanup_history,
            "<ONE_DRS_CLEANUP_PENDING>1", "<ONE_DRS_CLEANUP_PENDING>0");
        const auto cleanup_vm = [](const std::string& h)
        {
            return "<VM><ID>9</ID><STIME>1234</STIME><STATE>3</STATE>"
                "<HISTORY_RECORDS>" + h + "</HISTORY_RECORDS></VM>";
        };
        using one_drs_move_completion::cleanup_marker_pair;
        std::string before_vm, before_history, after_vm, after_history;
        check(cleanup_marker_pair(cleanup_vm(cleanup_history), cleanup_history,
                9, 3, "original", "leader", false, before_vm, before_history),
              "original cleanup marker pair is coherent");
        check(cleanup_marker_pair(cleanup_vm(cleanup_history), retired_history,
                9, 3, "original", "leader", false, after_vm, after_history) &&
                before_vm == after_vm && before_history == after_history,
              "partial original marker retirement is recognizable");
        check(!cleanup_marker_pair(cleanup_vm(cleanup_history), retired_history,
                9, 3, "original", "leader", true, after_vm, after_history),
              "partial retirement cannot acknowledge success");
        check(cleanup_marker_pair(cleanup_vm(retired_history), retired_history,
                9, 3, "original", "leader", true, after_vm, after_history) &&
                before_vm == after_vm && before_history == after_history,
              "both markers retired without other material changes");
        const auto changed_host = change(retired_history, "<HID>8", "<HID>10");
        check(!cleanup_marker_pair(cleanup_vm(cleanup_history), changed_host,
                9, 3, "original", "leader", false, after_vm, after_history),
              "different source host is never repairable as marker retirement");
        const auto missing_marker = change(retired_history,
            "<ONE_DRS_CLEANUP_PENDING>0</ONE_DRS_CLEANUP_PENDING>", "");
        check(!cleanup_marker_pair(cleanup_vm(missing_marker), retired_history,
                9, 3, "original", "leader", false, after_vm, after_history),
              "missing original cleanup marker is refused");
        const auto duplicate_marker = change(retired_history, "</HISTORY>",
            "<ONE_DRS_CLEANUP_PENDING>0</ONE_DRS_CLEANUP_PENDING></HISTORY>");
        check(!cleanup_marker_pair(cleanup_vm(duplicate_marker), retired_history,
                9, 3, "original", "leader", true, after_vm, after_history),
              "duplicate cleanup flag is refused");
        check(!cleanup_marker_pair(cleanup_vm(retired_history), retired_history,
                9, 3, "foreign", "leader", true, after_vm, after_history),
              "cleanup nonce cannot be substituted");
        check(cleanup_marker_pair(change(cleanup_vm(retired_history),
                "<STIME>1234", "<STIME>5678"), retired_history,
                9, 3, "original", "leader", true, after_vm, after_history) &&
                before_vm != after_vm,
              "terminal before/after comparison binds original VM incarnation");
        const std::string vm = "<VM><ID>9</ID><STIME>1234</STIME><UID>3</UID><GID>5</GID><STATE>3</STATE><LCM_STATE>3</LCM_STATE>"
            "<MONITORING><CPU>20</CPU></MONITORING><TEMPLATE><CPU>1</CPU><MEMORY>128</MEMORY>"
            "<VMGROUP><VMGROUP_ID>4</VMGROUP_ID><ROLE>replica</ROLE></VMGROUP></TEMPLATE>"
            "<USER_TEMPLATE><SCHED_REQUIREMENTS>ID = 7</SCHED_REQUIREMENTS><SCHED_MESSAGE>old</SCHED_MESSAGE></USER_TEMPLATE>"
            "<HISTORY_RECORDS><HISTORY><SEQ>1</SEQ><HID>7</HID><DS_ID>100</DS_ID></HISTORY></HISTORY_RECORDS></VM>";
        const auto vm_initial = projection("vm_pool", vm);
        check(vm_initial != projection("vm_pool", change(vm, "<STIME>1234", "<STIME>5678")), "original VM incarnation is material");
        check(vm_initial == projection("vm_pool", change(vm, "<MONITORING><CPU>20", "<MONITORING><CPU>90")), "soft VM monitoring is nonmaterial");
        check(vm_initial == projection("vm_pool", change(vm, "<SCHED_MESSAGE>old", "<SCHED_MESSAGE>new")), "scheduler log metadata is nonmaterial");
        check(vm_initial != projection("vm_pool", change(vm, "<TEMPLATE><CPU>1", "<TEMPLATE><CPU>3")), "VM requested CPU is material");
        check(vm_initial != projection("vm_pool", change(vm, "<UID>3", "<UID>8")), "VM owner is material");
        check(vm_initial != projection("vm_pool", change(vm, "ID = 7", "ID = 8")), "hard scheduling requirements are material");
        check(vm_initial != projection("vm_pool", change(vm, "<VMGROUP_ID>4", "<VMGROUP_ID>5")), "VMGroup membership is material");
        check(vm_initial != projection("vm_pool", change(vm, "<SEQ>1", "<SEQ>2")), "canonical native placement history is material");

        const auto history_upgrade = [](const std::string& before, const std::string& after)
        {
            ObjectXML old_xml(before), new_xml(after);
            std::vector<const char*> remove;
            if (!one_drs_material::history_default_upgrade(old_xml, new_xml, remove)) return false;
            for (const auto path : remove) { old_xml.remove_nodes(path); new_xml.remove_nodes(path); }
            std::ostringstream old_stream, new_stream;
            old_stream << old_xml; new_stream << new_xml;
            return projection("history", old_stream.str()) == projection("history", new_stream.str());
        };
        const std::string r8_history = "<HISTORY><OID>9</OID><SEQ>0</SEQ><HID>7</HID><DS_ID>100</DS_ID></HISTORY>";
        const std::string defaults = "<ENFORCED_ADMISSION_STATE>-1</ENFORCED_ADMISSION_STATE>"
            "<ENFORCED_ADMISSION_LCM_STATE>-1</ENFORCED_ADMISSION_LCM_STATE>"
            "<ENFORCED_ADMISSION_CANCELING>0</ENFORCED_ADMISSION_CANCELING>"
            "<ONE_DRS_CLEANUP_NONCE></ONE_DRS_CLEANUP_NONCE><ONE_DRS_CLEANUP_OWNER></ONE_DRS_CLEANUP_OWNER>"
            "<ONE_DRS_CLEANUP_PENDING>0</ONE_DRS_CLEANUP_PENDING><ENFORCED_SOURCE_SEQUENCE>-1</ENFORCED_SOURCE_SEQUENCE>"
            "<ENFORCED_SOURCE_HISTORY_STIME>0</ENFORCED_SOURCE_HISTORY_STIME><ENFORCED_SOURCE_VM_STIME>0</ENFORCED_SOURCE_VM_STIME>"
            "<ENFORCED_SOURCE_HID>-1</ENFORCED_SOURCE_HID><ENFORCED_SOURCE_CID>-1</ENFORCED_SOURCE_CID>"
            "<ENFORCED_SOURCE_DS_ID>-1</ENFORCED_SOURCE_DS_ID><ENFORCED_SOURCE_DEPLOY_ID></ENFORCED_SOURCE_DEPLOY_ID>";
        const auto upgraded_history = change(r8_history, "</HISTORY>", defaults + "</HISTORY>");
        check(history_upgrade(r8_history, upgraded_history), "R8 absent optional History fields accept only exact native defaults");
        check(history_upgrade(upgraded_history, upgraded_history), "existing native defaults remain unchanged");
        check(!history_upgrade(upgraded_history, r8_history), "present native optional identity cannot disappear");
        check(!history_upgrade(r8_history, change(upgraded_history, "<ENFORCED_SOURCE_SEQUENCE>-1", "<ENFORCED_SOURCE_SEQUENCE>0")),
              "nondefault source cursor cannot be injected during upgrade");
        check(!history_upgrade(r8_history, change(upgraded_history, "<ONE_DRS_CLEANUP_PENDING>0", "<ONE_DRS_CLEANUP_PENDING>1")),
              "pending cleanup cannot be injected during upgrade");
        check(!history_upgrade(r8_history, change(upgraded_history, "<ONE_DRS_CLEANUP_NONCE>", "<ONE_DRS_CLEANUP_NONCE>foreign")),
              "cleanup identity cannot be injected during upgrade");
        check(!history_upgrade(upgraded_history, change(upgraded_history, "<ENFORCED_SOURCE_VM_STIME>0", "<ENFORCED_SOURCE_VM_STIME>10")),
              "present original VM identity edits remain material");
        check(!history_upgrade(r8_history, change(upgraded_history, "</HISTORY>", "<ENFORCED_SOURCE_SEQUENCE>-1</ENFORCED_SOURCE_SEQUENCE></HISTORY>")),
              "duplicate upgrade identity is refused");
        check(!history_upgrade(r8_history, change(upgraded_history, "</HISTORY>", "<UNREVIEWED>value</UNREVIEWED></HISTORY>")),
              "unknown History fields remain material during upgrade");
        check(!history_upgrade(r8_history, change(upgraded_history, "<HID>7", "<HID>8")),
              "source host changes remain material during upgrade");
        const std::string user = "<USER><ID>3</ID><ENABLED>1</ENABLED><GID>5</GID><GROUPS><ID>5</ID></GROUPS>"
            "<PASSWORD>private-placeholder</PASSWORD><LOGIN_TOKEN>placeholder</LOGIN_TOKEN><TEMPLATE/></USER>";
        check(projection("user_pool", user) == projection("user_pool", change(user, "private-placeholder", "rotated-placeholder")), "credential material is excluded from projection");
        check(projection("user_pool", user) != projection("user_pool", change(user, "<ENABLED>1", "<ENABLED>0")), "native owner revocation is material");
        check(projection("user_pool", user) != projection("user_pool", change(user, "<GROUPS><ID>5", "<GROUPS><ID>6")), "native owner group membership is material");
        ObservedHost observed(host);
        bool matched = false;
        char* detail = nullptr;
        std::string error;
        {
            one_drs_material::RequirementTrace trace(observed);
            check(observed.eval_bool("ID = 7 & CLUSTER_ID = 4", matched, &detail) == 0 && matched, "actual native fixed-ID expression evaluates");
            if (detail) { std::free(detail); detail = nullptr; }
            check(trace.supported(error), "native XPath document-order ID result is fenced");
        }
        {
            one_drs_material::RequirementTrace trace(observed);
            check(observed.eval_bool("LAYERSENTRY_RACK = \"rack-a\"", matched, &detail) == 0 && matched, "actual native owned-label expression evaluates");
            if (detail) { std::free(detail); detail = nullptr; }
            check(trace.supported(error), "persisted owned-label requirement is supported");
        }
        {
            one_drs_material::RequirementTrace trace(observed);
            check(observed.eval_bool("FREE_CPU > 0", matched, &detail) == 0 && matched, "actual native telemetry expression evaluates");
            if (detail) { std::free(detail); detail = nullptr; }
            check(!trace.supported(error) && error.find("/HOST/MONITORING/") != std::string::npos, "unfenced telemetry hard input is explicitly unsupported");
        }
        {
            one_drs_material::RequirementTrace trace(observed);
            observed.eval_bool("MISSING = 0", matched, &detail);
            if (detail) { std::free(detail); detail = nullptr; }
            check(!trace.supported(error), "unresolved hard input fails closed");
        }
        for (const auto& test : std::vector<std::pair<std::string, int>>{
            {"", one_drs_admission::PROOF_REQUIRED},
            {"<ENABLED/>", one_drs_admission::PROOF_REQUIRED},
            {"<ENABLED>MAYBE</ENABLED>", one_drs_admission::PROOF_REQUIRED},
            {"<ENABLED>YES</ENABLED><ENABLED>NO</ENABLED>", one_drs_admission::PROOF_REQUIRED},
            {"<ENABLED>YES</ENABLED>", one_drs_admission::OK},
            {"<ENABLED>NO</ENABLED>", one_drs_admission::UNPROTECTED}})
        {
            ObjectXML cluster("<CLUSTER><TEMPLATE><ONE_DRS>" + test.first + "</ONE_DRS></TEMPLATE></CLUSTER>");
            check(one_drs_admission::protection_policy(cluster, error) == test.second,
                  "native explicit policy identity is authoritative and fail closed");
        }
        const std::string action = "<ACTION><VM_ID>7</VM_ID><OPERATION>migrate</OPERATION><HOST_ID>2</HOST_ID>"
            "<DS_ID>1</DS_ID><ELIGIBILITY_SHA256>" + std::string(64, 'a') +
            "</ELIGIBILITY_SHA256><NIC><NIC_ID>4</NIC_ID><NETWORK_ID>19</NETWORK_ID></NIC>"
            "<NIC><NIC_ID>1</NIC_ID><NETWORK_ID>11</NETWORK_ID></NIC></ACTION>";
        Plan plan;
        check(plan.from_xml("<PLAN><ID>0</ID>" + action + "</PLAN>") == 0,
              "actual native Plan accepts emitted action identity");
        const std::string framed = "25:one-drs-native-outcome-v1;1:0;1:1;1:7;7:migrate;1:2;1:1;64:" +
            std::string(64, 'a') + ";1:2;1:4;2:19;1:1;2:11;";
        check(one_drs_admission::outcome_sha256(plan) == one_util::sha256_digest(framed),
              "native outcome hash matches optimizer golden framing and NIC order");
        one_drs_admission::Proof proof;
        proof.input = {std::string(64, '1'), std::string(64, '2'), std::string(64, '3'), std::string(64, '4'), "OPTIMIZE", 0};
        proof.protection = "PROTECTED"; proof.steps = 1;
        proof.outcome_sha256 = one_drs_admission::outcome_sha256(plan);
        Plan roundtrip;
        check(roundtrip.from_xml("<PLAN><ID>0</ID>" + proof.to_xml() + action + "</PLAN>") == 0 &&
              roundtrip.admission_proof().to_xml() == proof.to_xml(),
              "actual native Plan preserves exact optimizer proof");
        check(roundtrip.from_xml("<PLAN><ID>0</ID>" + proof.to_xml() + proof.to_xml() + action + "</PLAN>") != 0,
              "duplicate native plan proof is refused");
        one_drs_admission::Proof invalid;
        auto malformed = proof; malformed.steps = 4097;
        check(!invalid.from_xml(malformed.to_xml(), error),
              "native proof action bound is enforced");
        malformed = proof; malformed.input.mode = "PLACE";
        check(!invalid.from_xml(malformed.to_xml(), error),
              "native proof mode and resource are bound");
        std::string output;
        check(!one_drs_material::project("host_pool", "<VM/>", output, error), "wrong canonical record root is rejected");
        check(!one_drs_material::project("host_pool", "<!DOCTYPE HOST [<!ENTITY a 'x'>]><HOST/>", output, error), "DTD-bearing canonical record is rejected");
        check(!one_drs_material::project("unexpected_pool", "<HOST/>", output, error), "unknown projection table is rejected");
        std::cout << "PASS " << checks << " native material projection and actual expression checks\n";
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << "FAIL after " << checks << " checks: " << error.what() << '\n';
        return 1;
    }
}
