import unittest
from types import SimpleNamespace
from xsdata.formats.dataclass.models.generics import AnyElement
from lib.optimizer_parser import OptimizerParser

def vm(*tags):
    return SimpleNamespace(user_template=SimpleNamespace(any_element=list(tags)))

def tag(value="production",**kw):
    return AnyElement(qname="LAYERSENTRY_ENVIRONMENT",text=value,**kw)

class ProductionTag(unittest.TestCase):
    def test_exact_scalar_only(self):
        for value,expected in [("production",True),("Production",False),(" production",False),("production ",False),("development",False),("",False)]:
            with self.subTest(value=value):
                self.assertEqual(OptimizerParser._production_vm(vm(tag(value))),expected)
        self.assertFalse(OptimizerParser._production_vm(vm()))
        self.assertFalse(OptimizerParser._production_vm(SimpleNamespace(user_template=None)))

    def test_ambiguous_and_nonscalar(self):
        for tags in [(tag(),tag()),(tag(),tag("development")),(tag(children=[AnyElement(qname="VALUE",text="production")]),),(tag(attributes={"authority":"unverified"}),)]:
            with self.subTest(tags=tags), self.assertRaises(ValueError):
                OptimizerParser._production_vm(vm(*tags))
