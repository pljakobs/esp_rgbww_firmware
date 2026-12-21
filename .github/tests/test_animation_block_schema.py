"""Verify the flat animation-block timeline on app-data scenes."""

import json
import unittest
from pathlib import Path

from jsonschema import Draft7Validator
from referencing import Resource
from referencing.jsonschema import DRAFT7


ROOT = Path(__file__).resolve().parents[2]


class AnimationBlockSchemaTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.schema = json.loads((ROOT / "app-data.cfgdb").read_text())
        cls.projection = json.loads((ROOT / "schema/app-data.schema.json").read_text())
        cls.scene = cls.schema["properties"]["scenes"]["items"]["properties"]
        cls.block = cls.schema["$defs"]["animation_block"]

    def test_scene_carries_a_flat_block_list_replacing_settings(self):
        blocks = self.scene["blocks"]
        self.assertEqual(blocks["items"], {"$ref": "#/$defs/animation_block"})
        # The legacy settings array is gone; blocks is the single scene timeline.
        self.assertNotIn("settings", self.scene)
        # Blocks are optional: absence must stay legal for stored scenes.
        self.assertNotIn("blocks", self.schema["properties"]["scenes"]["items"].get("required", []))

    def color_union(self):
        # ConfigDB resolves "#/$defs/..." only within the same file, so the
        # color union is spelled out inline instead of referencing defs' color.
        return {
            "oneOf": [
                {"$ref": "#/$defs/Preset"},
                {"$ref": "defs/$defs/hsv"},
                {"$ref": "defs/$defs/hsvct"},
                {"$ref": "defs/$defs/raw"},
            ]
        }

    def test_block_requires_only_an_id_and_targets_by_uuid(self):
        self.assertEqual(self.block["required"], ["id"])
        properties = self.block["properties"]
        self.assertEqual(properties["light_id"]["default"], "")
        self.assertEqual(properties["color"], self.color_union())
        self.assertEqual(
            {k: v for k, v in properties["from"].items() if k != "description"},
            self.color_union(),
        )
        self.assertEqual(properties["transition"], {"$ref": "#/$defs/transition"})

    def test_transition_definition_is_shared(self):
        transition = self.schema["$defs"]["transition"]
        self.assertEqual(
            set(transition["properties"]), {"d", "t", "s", "cmd", "q", "r"}
        )
        # Scene-level and per-block transitions use the shared def.
        self.assertEqual(self.scene["transition"], {"$ref": "#/$defs/transition"})
        self.assertEqual(self.block["properties"]["transition"], {"$ref": "#/$defs/transition"})

    def test_block_instances_validate(self):
        # Validate against the whole schema so "#/$defs/..." refs resolve.
        validator = Draft7Validator(self.schema)
        self.assertTrue(
            validator.is_valid(
                {
                    "id": "b1",
                    "light_id": "light-uuid",
                    "controller_id": "c1",
                    "pos": 0,
                    "color": {"hsvct": {"h": 30, "s": 80, "v": 60, "ct": 2700}},
                    "transition": {"t": 2000},
                }
            )
        )
        blockValidator = Draft7Validator(
            self.block, resolver=Resource.from_contents(self.schema, default_specification=DRAFT7)
        )
        self.assertFalse(blockValidator.is_valid({"light_id": "no-id"}))
        self.assertFalse(blockValidator.is_valid({"id": 5}))

    def test_generated_projection_preserves_the_block_contract(self):
        # The projection rewrites "#/$defs/..." refs to "#/definitions/...".
        projected = self.projection["properties"]["scenes"]["items"]["properties"]["blocks"]
        self.assertEqual(projected["items"], {"$ref": "#/definitions/animation_block"})
        projectedBlock = self.projection["definitions"]["animation_block"]
        self.assertEqual(projectedBlock["required"], self.block["required"])
        for name, prop in self.block["properties"].items():
            expected = json.loads(
                json.dumps(prop)
                .replace("#/$defs/", "#/definitions/")
                .replace("defs/$defs/", "#/definitions/")
            )
            self.assertEqual(projectedBlock["properties"][name], expected)
        self.assertEqual(
            self.projection["definitions"]["transition"], self.schema["$defs"]["transition"]
        )


if __name__ == "__main__":
    unittest.main()