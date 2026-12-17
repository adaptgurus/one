"""Forecast failures fall back to measured usage; invalid measurements fail closed."""
import math
import unittest
from types import SimpleNamespace as NS
from unittest.mock import patch

from lib.optimizer_parser import OptimizerParser


class PredictiveInputTests(unittest.TestCase):
    def parser(self, weight=0.5):
        parser = OptimizerParser.__new__(OptimizerParser)
        parser.config = {"PREDICTIVE": weight}
        return parser

    def test_valid_forecast_weighting(self):
        self.assertEqual(self.parser()._apply_predictive_adjustment(10, 20), 15)
        self.assertEqual(self.parser(1)._apply_predictive_adjustment(10, 20), 20)

    def test_disabled_prediction_preserves_measurement(self):
        for forecast in [None, float("inf"), float("nan"), -1, 20]:
            with self.subTest(forecast=forecast):
                self.assertEqual(self.parser(0)._apply_predictive_adjustment(10, forecast), 10)

    def test_absent_forecast_uses_current_measurement(self):
        self.assertEqual(self.parser()._apply_predictive_adjustment(10), 10)

    def test_invalid_forecasts_cannot_pollute_the_optimizer(self):
        for forecast in [None, float("inf"), -float("inf"), float("nan"), "invalid", "", {}, -1, 0]:
            with self.subTest(forecast=forecast):
                result = self.parser()._apply_predictive_adjustment(10, forecast)
                self.assertEqual(result, 10)
                self.assertTrue(math.isfinite(result))

    def test_invalid_measured_usage_is_not_hidden_by_a_forecast(self):
        for current in [None, float("inf"), -float("inf"), float("nan"), -1, "invalid", {}]:
            for weight in [0, 0.5, 1]:
                with self.subTest(current=current, weight=weight), self.assertRaisesRegex(ValueError, "measured resource usage"):
                    self.parser(weight)._apply_predictive_adjustment(current, 20)

    def test_zero_measured_usage_remains_valid(self):
        self.assertEqual(self.parser()._apply_predictive_adjustment(0, 20), 10)
        self.assertEqual(self.parser()._apply_predictive_adjustment(0), 0)

    def test_invalid_prediction_weights_fail_configuration(self):
        for weight in [None, -0.01, 1.01, float("inf"), -float("inf"), float("nan"), "invalid", {}]:
            with self.subTest(weight=weight), self.assertRaisesRegex(ValueError, "PREDICTIVE"):
                self.parser(weight)._apply_predictive_adjustment(10, 20)

    def test_effective_cluster_weight_validates_default_and_override(self):
        self.assertEqual(OptimizerParser._effective_predictive({"PREDICTIVE": 0}, 0.5), 0)
        self.assertEqual(OptimizerParser._effective_predictive({"PREDICTIVE": None}, 0.5), 0.5)
        for value in [-1, 2, float("inf"), float("nan"), "invalid"]:
            with self.subTest(value=value):
                with self.assertRaisesRegex(ValueError, "PREDICTIVE"):
                    OptimizerParser._effective_predictive({}, value)
                with self.assertRaisesRegex(ValueError, "PREDICTIVE"):
                    OptimizerParser._effective_predictive({"PREDICTIVE": value}, 0)


    def parse_native_host(self, measured_memory, forecast_memory, measured_cpu, forecast_cpu):
        host = NS(id=0, cluster_id=0, state=2, template=NS(children=[]),
                  host_share=NS(max_mem=1048576, mem_usage=0, max_cpu=100,
                                cpu_usage=measured_cpu, pci_devices=NS(pci=[])),
                  monitoring=NS(capacity=NS(used_memory=measured_memory,
                                           used_memory_forecast=forecast_memory,
                                           used_cpu_forecast=forecast_cpu)))
        parser = self.parser()
        parser.mode = "PLACE"
        parser._reserve_input = None
        parser._reserve_state = None
        parser._confidential_capacity = {}
        parser.scheduler_driver_action = NS(host_pool=NS(host=[host]))
        with patch.object(OptimizerParser, "_parse_local_dstore_capacities", return_value={}), \
             patch.object(OptimizerParser, "_build_net_capacity", return_value=0.0), \
             patch.object(OptimizerParser, "_build_pci_devices", return_value=[]):
            return parser._parse_host_capacities()[0]

    def test_native_host_parser_falls_back_with_correct_resource_units(self):
        host = self.parse_native_host(524288, float("inf"), 25, float("nan"))
        self.assertEqual(host.memory.usage, 512)
        self.assertEqual(host.cpu.usage, 0.25)
        self.assertTrue(math.isfinite(host.memory.usage))
        self.assertTrue(math.isfinite(host.cpu.usage))

    def test_native_host_parser_refuses_nonfinite_measured_capacity(self):
        with self.assertRaisesRegex(ValueError, "measured resource usage"):
            self.parse_native_host(float("inf"), 524288, 25, 50)


if __name__ == "__main__":
    unittest.main()
