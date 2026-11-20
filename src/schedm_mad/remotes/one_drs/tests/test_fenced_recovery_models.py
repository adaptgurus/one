"""Source fixtures only; these checks do not assert a live native fence."""
import base64
import unittest

from xsdata.formats.dataclass.parsers import XmlParser
from xsdata.formats.dataclass.parsers.config import ParserConfig
from xsdata.formats.dataclass.serializers import XmlSerializer

from lib.models.host import Host
from lib.models.scheduler_driver_action import SchedulerDriverAction


class FencedRecoveryModels(unittest.TestCase):
    def setUp(self):
        self.parser = XmlParser(config=ParserConfig(fail_on_unknown_properties=True))

    def test_native_host_fields_survive_strict_roundtrip(self):
        data = '<HOST><ID>0</ID><NAME>owned</NAME><FENCE_INCARNATION>' + 'a' * 64
        data += '</FENCE_INCARNATION><FENCE_ERROR_EPOCH>' + 'b' * 64
        data += '</FENCE_ERROR_EPOCH><STATE>3</STATE><PREV_STATE>2</PREV_STATE></HOST>'
        host = self.parser.from_string(data, Host)
        self.assertEqual(host.fence_incarnation, 'a' * 64)
        self.assertEqual(host.fence_error_epoch, 'b' * 64)
        restored = self.parser.from_string(XmlSerializer().render(host), Host)
        self.assertEqual(restored, host)

    def test_legacy_native_host_stays_unbound(self):
        host = self.parser.from_string('<HOST><ID>0</ID><NAME>legacy</NAME><STATE>3</STATE></HOST>', Host)
        self.assertIsNone(host.fence_incarnation)
        self.assertIsNone(host.fence_error_epoch)

    def test_exact_facts_in_native_scheduler_input_survive_roundtrip(self):
        envelope = base64.b64encode(b'<ONE_DRS_FENCE_PROOF>source-fixture</ONE_DRS_FENCE_PROOF>').decode()
        data = '<SCHEDULER_DRIVER_ACTION><ONE_DRS_FENCED_RECOVERY><SOURCE><HOST_ID>0</HOST_ID>'
        data += '<CLAIM_SHA256>' + 'c' * 64 + '</CLAIM_SHA256><ENVELOPE>' + envelope
        data += '</ENVELOPE><VM_IDS><ID>12</ID><ID>19</ID></VM_IDS></SOURCE></ONE_DRS_FENCED_RECOVERY></SCHEDULER_DRIVER_ACTION>'
        parsed = self.parser.from_string(data, SchedulerDriverAction)
        source = parsed.one_drs_fenced_recovery.source[0]
        self.assertEqual(source.host_id, 0)
        self.assertEqual(source.claim_sha256, 'c' * 64)
        self.assertEqual(source.envelope, envelope)
        self.assertEqual(source.vm_ids.id, [12, 19])
        restored = self.parser.from_string(XmlSerializer().render(parsed), SchedulerDriverAction)
        self.assertEqual(restored.one_drs_fenced_recovery, parsed.one_drs_fenced_recovery)

    def test_absent_or_empty_context_never_mints_authority(self):
        absent = self.parser.from_string('<SCHEDULER_DRIVER_ACTION/>', SchedulerDriverAction)
        self.assertIsNone(absent.one_drs_fenced_recovery)
        empty = self.parser.from_string('<SCHEDULER_DRIVER_ACTION><ONE_DRS_FENCED_RECOVERY/></SCHEDULER_DRIVER_ACTION>', SchedulerDriverAction)
        self.assertEqual(empty.one_drs_fenced_recovery.source, [])

    def test_unknown_context_field_is_refused(self):
        data = '<SCHEDULER_DRIVER_ACTION><ONE_DRS_FENCED_RECOVERY><AUTHORITY_OVERRIDE>YES</AUTHORITY_OVERRIDE></ONE_DRS_FENCED_RECOVERY></SCHEDULER_DRIVER_ACTION>'
        with self.assertRaises(Exception):
            self.parser.from_string(data, SchedulerDriverAction)


if __name__ == '__main__':
    unittest.main()
