"""Generate the proposed Recomp Achievements set from the reviewable entries below."""
import json
from pathlib import Path

# Each tuple: PS4 trophy ID, proposed title, description, points, category.
# Categories: win (base story completion), base, bonus (Left Behind / Grounded).
ENTRIES = [
    (1, "Firefly Remembrance", "Collect every Firefly pendant in the main story.", 25, "base"),
    (2, "Comics Collection", "Find every comic in the main story.", 10, "base"),
    (3, "Traces of the Past", "Collect every main-story artifact.", 25, "base"),
    (4, "Lessons Learned", "Collect every training manual in the main story.", 10, "base"),
    (5, "Nothing Left Behind", "Complete the main story's collectible collections.", 50, "base"),
    (6, "A Tool for Every Job", "Craft each available item at least once.", 5, "base"),
    (7, "Doors Worth Opening", "Open every door that requires a shiv.", 10, "base"),
    (8, "Survival Training", "Purchase every supplement upgrade for Joel.", 25, "base"),
    (9, "Workshop Complete", "Fully upgrade every weapon in the main story.", 50, "base"),
    (10, "Taking the Time", "Hear every optional conversation in the main story.", 25, "base"),
    (11, "A Moment of Levity", "Hear all of Ellie's optional jokes.", 25, "base"),
    (12, "The Journey's End", "Finish the main story on Easy or above.", 10, "win"),
    (13, "A Hard Road", "Finish the main story on Normal or above.", 10, "base"),
    (14, "Against the Odds", "Finish the main story on Hard or above.", 25, "base"),
    (15, "Survivor's Journey", "Finish the main story on Survivor or above.", 50, "base"),
    (16, "Another Journey", "Finish New Game Plus on Easy or above.", 10, "base"),
    (17, "Prepared for More", "Finish New Game Plus on Normal or above.", 10, "base"),
    (18, "No Easy Return", "Finish New Game Plus on Hard or above.", 25, "base"),
    (19, "Survivor Once More", "Finish New Game Plus on Survivor or above.", 50, "base"),
    (24, "Back to the Mall", "Finish Left Behind on Easy or above.", 5, "bonus"),
    (25, "The Way Back", "Finish Left Behind on Normal or above.", 10, "bonus"),
    (26, "A Tougher Memory", "Finish Left Behind on Hard or above.", 25, "bonus"),
    (27, "Surviving the Past", "Finish Left Behind on Survivor or above.", 50, "bonus"),
    (28, "Time Together", "Hear every optional conversation in Left Behind.", 10, "bonus"),
    (29, "Memories Collected", "Find every collectible in Left Behind.", 10, "bonus"),
    (30, "Arcade Detour", "Try the racing arcade machine in Left Behind.", 5, "bonus"),
    (31, "Flawless Fight", "Win the imagined arcade fight without taking a hit.", 10, "bonus"),
    (32, "Water Fight Winner", "Win the water-gun contest in Left Behind.", 5, "bonus"),
    (33, "Brick Contest Winner", "Win the brick-throwing contest in Left Behind.", 5, "bonus"),
    (48, "Grounded Journey", "Finish the main story on Grounded.", 50, "bonus"),
    (49, "Grounded Again", "Finish New Game Plus on Grounded.", 50, "bonus"),
]


def build():
    achievements = []
    for trophy, title, description, points, category in ENTRIES:
        entry = {
            "id": trophy,
            "title": title,
            "description": description,
            "points": points,
            "event": f"ps4_trophy_00_{trophy:03d}",
        }
        if category == "win":
            entry["type"] = "win"
        if category == "bonus":
            entry["bonus"] = True
        achievements.append(entry)
    return {"format": 1, "game": "tlou-remastered-pc", "source": "events", "achievements": achievements}


if __name__ == "__main__":
    destination = Path(__file__).with_name("tlou-remastered-pc.json")
    destination.write_text(json.dumps(build(), ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(f"Wrote {len(ENTRIES)} achievements to {destination}")
