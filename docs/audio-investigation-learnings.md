# Audio investigation learnings (December 2026)

At 44.1 kHz / 64 frames the callback budget is 1.451 ms. Sustained overload
also reproduced on Load without Save, including with a byte-identical local
session: no distinct post-Save cause was established. Two active Serum
instruments accounted for 44% of callback work and Kontakt 16%; bypassing
the two instruments sharply reduced overruns but changes the performance.
Stations and plugin calls currently render sequentially. Preserve both
instruments audibly when comparing live and frozen playback.

Windows traces confirmed the Focusrite callback already had Pro Audio MMCSS;
registration returned 1552 (already in a task). The trial did not demonstrate
a post-Save benefit. Do not carry the experimental ASIO wrapper forward.
Skipping empty note-off retries and caching MIDI source state per destination
did not improve either 64-frame trial and were withdrawn. Larger buffers
helped, with variable results: a workaround rather than a demonstrated fix.

Measure callback work and arrival gaps separately, with bounded telemetry and
off-thread reporting. Compare uninterrupted playback, pause/resume and Save
to local versus synced storage. Missing ASIO status flags do not prove clean
audio. Preserve recording alignment, MIDI routing and deterministic mixing;
keep allocation, locks and waits off the callback. See the [VST freeze plan](vst-freeze-plan.md)
for the next capacity experiment, and the transition plan for operation
ownership, muted readiness and safe immutable asset reuse.
