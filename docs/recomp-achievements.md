# Recomp Achievements integration

When started by RecompLauncher, the runtime forwards trophy events through the
Recomp Achievements SDK. A [proposed list](achievement-set/tlou-remastered-pc.json)
and [review notes](achievement-set/SUBMISSION-NOTES.md) are included for discussion.
They need review and publication by the Recomp Achievements team before the events
can unlock anything in their service.

Event names are `ps4_trophy_LL_NNN`, where `LL` is the two-digit PS4 trophy
service label and `NNN` the three-digit trophy ID. The Last of Us Remastered
uses service label 00. The runtime reports saved trophy flags as earlier events
when it first opens a trophy context; it reports a newly unlocked trophy once,
at the same point where it saves and displays the trophy. Earlier events are
never evidence of an unlock earned during the current session.

This integration marks the session Casual. Save-load and cheat detection, the
event names and any ranked eligibility need review with the achievement-set
maintainers. The game still saves and displays its own trophies normally.
Without `RL_SESSION` or `RL_ACH_TEST` no SDK worker is started.

For SDK test mode, set `RL_ACH_TEST=1` before starting the game. It logs the
events without contacting RecompLauncher. See the SDK's `docs/adding-it.md` for
testing against a draft list and its `docs/SPEC.md` for the event format.
