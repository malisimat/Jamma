# Rack freeze

## Serial reference

Run the native tests with `--gtest_filter=RackFreeze.*` as described in
[the build guide](build.md). The fixture constructs two fresh Stations in
separate runs of the same 64-frame input sequence. Each has three instruments
listening on MIDI channel 1. Each lap has a different impulse level and onset
for each instrument, so a missing voice, fallback or duplicate is audible in
the sample comparison.

| Fixture owner | Accepted input | Candidate |
| --- | --- | --- |
| Keys MIDI stream | Only its captured stream | Yes |
| Bass take | Only its captured stream | Yes |
| Shared Station instrument | Immediate input, even between notes | No |

Check the accepted Station snapshot. A captured rack moves from the live
group into exactly one lane in [StationLiveRacks](../JammaLib/src/engine/StationLiveRacks.cpp#L787-L797).
[Station](../JammaLib/src/engine/Station.cpp#L2097-L2161) identifies the owning
stream and marks dedicated routes recorded-only. [MidiDelivery](../JammaLib/src/midi/MidiDelivery.cpp#L104-L149)
resolves live winners independently of [recorded winners](../JammaLib/src/midi/MidiDelivery.cpp#L224-L277).
A retained binding with zero accepted channels is not a winning route.
A general take or Loop rack may still receive a keyboard. Never decide from
rack depth, the last note, or the plugin filename.

The previous hardware investigation attributed 44% of callback work to two
Serum instances together and 16% to Kontakt. The surviving totals do not
identify the owning racks. A live or shared instance contributes **zero**
recoverable work. The fixture exercises routing and signal equivalence only.
No hardware capacity improvement has been measured here.
