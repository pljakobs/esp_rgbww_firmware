"""Verify the sync-lifecycle status flag on app-data items (ADR 0002 tombstones)."""

import json
import unittest
from pathlib import Path

from jsonschema import Draft7Validator

ROOT = Path(__file__).resolve().parents[2]

STATUSES = ["new", "updated", "active", "deleting", "deleted"]
SYNCABLE = ("presets", "groups", "scenes")


class StatusSchemaTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.schema = json.loads((ROOT / "app-data.cfgdb").read_text())
        cls.projection = json.loads((ROOT / "schema/app-data.schema.json").read_text())

    def test_every_syncable_item_carries_the_status_flag(self):
        for category in SYNCABLE:
            with self.subTest(category=category):
                status = self.schema["properties"][category]["items"]["properties"]["status"]
                self.assertEqual(status["type"], "string")
                self.assertEqual(status["enum"], STATUSES)
                self.assertEqual(status["default"], "active")
                # Absent status must stay legal so pre-5.3 stored objects need no migration.
                self.assertNotIn("status", self.schema["properties"][category]["items"].get("required", []))

    def test_status_values_are_validated(self):
        validator = Draft7Validator(self.schema["properties"]["scenes"]["items"]["properties"]["status"])
        for value in STATUSES:
            with self.subTest(valid=value):
                self.assertTrue(validator.is_valid(value))
        for value in ("deleted ", "ACTIVE", "", 1, None, True):
            with self.subTest(invalid=value):
                self.assertFalse(validator.is_valid(value))

    def test_generated_projection_preserves_the_status_contract(self):
        for category in SYNCABLE:
            with self.subTest(category=category):
                source = self.schema["properties"][category]["items"]["properties"]["status"]
                projected = self.projection["properties"][category]["items"]["properties"]["status"]
                self.assertEqual(projected, source)


if __name__ == "__main__":
    unittest.main()