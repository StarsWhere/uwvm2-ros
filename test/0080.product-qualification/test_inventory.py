"""The planning ledger must cover public imports without granting evidence."""
from pathlib import Path
import json
import unittest

from inventory import generate
from receipt import DIMENSIONS


class InventoryContracts(unittest.TestCase):
    def test_public_imports_are_unique_and_untested(self):
        source = Path(__file__).resolve().parents[2]
        rows = generate(source, source / "tools/ci/linux_smoke/frozen-sdk")
        self.assertEqual(len({row["id"] for row in rows}), len(rows))
        ros = [row for row in rows if row["category"] == "ros-import"]
        wasi = [row for row in rows if row["category"] == "wasi-import"]
        catalogue = json.loads((source / "tools/ros_scene/interface-catalogue.json").read_text())
        self.assertEqual({row["namespace"] for row in ros if row.get("deprecated")}, set(catalogue["deprecated_modules"]))
        current = {row["export"] for row in ros if row["namespace"] == "uwvm_ros_v2"}
        self.assertEqual(current, {op["name"] for op in catalogue["operations"] if op["implementation"] == "registered_local"})
        self.assertTrue({"abi", "capability.open", "capability.close"} <= current)
        self.assertIn("sdk/v2/c", {row["id"] for row in rows})
        self.assertTrue(any(row["export"] == "fd_write" for row in wasi))
        self.assertTrue(any(row["export"] == "fd_write_wasm64" for row in wasi))
        self.assertEqual(sum(row["export"] == "sock_accept" for row in wasi), 1)
        for row in rows:
            self.assertEqual(set(row["dimensions"]), set(DIMENSIONS))
            self.assertTrue(all(value == {"status": "UNTESTED", "evidence": []} for value in row["dimensions"].values()))


if __name__ == "__main__":
    unittest.main()
