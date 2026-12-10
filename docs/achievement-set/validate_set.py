"""Validate the proposed list without touching a launcher profile or game saves."""
import json
from pathlib import Path
from create_set import build

path = Path(__file__).with_name("tlou-remastered-pc.json")
data = json.loads(path.read_text(encoding="utf-8"))
assert data == build(), "JSON differs from the reviewable source entries"
entries = data["achievements"]
expected = set(range(1, 20)) | set(range(24, 34)) | {48, 49}
assert data["format"] == 1 and data["game"] == "tlou-remastered-pc" and data["source"] == "events"
assert len(entries) == 31 and {entry["id"] for entry in entries} == expected
assert len({entry["event"] for entry in entries}) == 31
assert all(entry["event"] == f"ps4_trophy_00_{entry['id']:03d}" for entry in entries)
assert all(entry["points"] in {5, 10, 25, 50} and entry["title"] and entry["description"] for entry in entries)
assert [entry["id"] for entry in entries if entry.get("type") == "win"] == [12]
assert {entry["id"] for entry in entries if entry.get("bonus")} == set(range(24, 34)) | {48, 49}
print("Valid: 31 achievements, 19 core and 12 bonus, with matching trophy events")
