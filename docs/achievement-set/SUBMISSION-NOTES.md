# Proposed Recomp Achievements set: The Last of Us Remastered PC port

Status: **draft for maintainer review; not submitted or approved**.

The accompanying `tlou-remastered-pc.json` proposes 31 event-based achievements
for the TLOU port's Recomp Achievements integration. It uses original display
names and descriptions, with triggers based on the game's existing trophy IDs.
It is a proposal for a set made for Recomp Achievements, not a PlayStation or
RetroAchievements export.

- 19 base-game achievements are required for Mastered; the Easy story-completion
  event is the single `win` entry for Beaten.
- 10 Left Behind and 2 Grounded-mode achievements are bonus entries, worth
  points but excluded from Beaten and Mastered.
- The PlayStation platinum (ID 0), base multiplayer (IDs 20–23), and multiplayer
  map-pack trophies (IDs 34–47) are omitted. The port does not support Factions.
- The IDs are the PS4 trophy IDs; events use the integration branch's stable
  `ps4_trophy_00_NNN` naming. These achievement IDs are proposed, not assigned
  or approved by Recomp Achievements.
- Point values and the base/bonus split are recommendations for maintainers to
  adjust. Difficulties are described as "or above" based on the expected PS4
  difficulty-trophy stacking, which the PS4 trophy guide reports; verify this
  in the PC port with actual gameplay before approval.
- No `versions`, `copies`, or `voids` claim is included: the proposed SDK
  integration is not in an official release yet, and its gameplay and settings
  have not been independently validated for this set.
- The integration currently marks all unlocks Casual. Earlier unlocks are sent
  as earlier events; ranked eligibility and save/cheat detection need review.

Validation needed before publication: confirm the mapping and difficulty
stacking through actual gameplay (including a normal or higher story finish),
test Left Behind and Grounded unlocks, verify each trophy is reachable in this
port and build, and agree on wording, points and event names with the Recomp
Achievements team. The SDK and launcher tests verify the event path, not these
gameplay conditions.

Completed checks: JSON structure, unique IDs and event names, documented point
values, core/bonus membership, and comparison of the 31 IDs with the PS4 trophy
reference. SDK test mode loaded this set and resolved all 31 simulated event
names to the expected entries without errors. No player saves or accounts were
used. Run `python docs/achievement-set/validate_set.py` from the repository root for the
local structural checks.

Suggested submission text:

> Proposed event-based single-player set for `tlou-remastered-pc`, alongside
> its SDK integration branch. It maps existing trophy-service IDs to 19 base
> achievements and 12 bonus achievements, excluding multiplayer and platinum.
> Please review the event names, originality policy, point values, bonus split,
> eligibility and the outstanding gameplay verification before publishing.

Reference material: the [Recomp Achievements set specification](https://github.com/elripalda/RecompAchievements/blob/main/docs/SPEC.md)
and the [PS4 trophy-ID reference](https://trophies.fbritoferreira.com/games/the-last-of-us-remastered-npwr06418-00).
The [PS4 guide](https://www.playstationtrophies.org/game/the-last-of-us-remastered/guide/)
reports difficulty trophies stack; this has not been tested in the port.
