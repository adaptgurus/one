"""Preserve optional native server-owned recovery History metadata."""
import unittest
from xsdata.formats.dataclass.parsers import XmlParser
from lib.models.vm import Vm

class RecoveryHistory(unittest.TestCase):
    def test_native_optional_recovery_nonce(self):
        from xsdata.formats.dataclass.parsers.config import ParserConfig
        parser=XmlParser(config=ParserConfig(fail_on_unknown_properties=False))
        for nonce in ("", "a"*64):
            field=("<RECOVERY_ATTEMPT_NONCE>"+nonce+"</RECOVERY_ATTEMPT_NONCE>") if nonce else ""
            raw="<VM><ID>41</ID><HISTORY_RECORDS><HISTORY><SEQ>4</SEQ>"+field+"</HISTORY></HISTORY_RECORDS></VM>"
            parsed=parser.from_string(raw,Vm)
            self.assertEqual(parsed.history_records.history[0].recovery_attempt_nonce,nonce or None)
