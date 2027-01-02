# Jamma Documentation

## Launch with a specific rig

```powershell
.\Jamma.exe --rig "C:\Rigs\Stage setup.rig"
.\Jamma.exe --jam "Set.jam" --rig "Stage setup.rig"
```

`--rig` selects a rig for this run. Without `--jam`, Jamma uses the usual startup session.
An unreadable or invalid requested file stops startup. Rig **Save** targets the selected
rig. Use **Set as Default** to change the startup choice explicitly.

In the running app, **Load** can apply routing changes while audio is running and
triggers are idle. If device or other startup settings differ, launch with `--rig`.

## Developer Resources

- [Build and Test Guide](build.md)
- [Portable Windows releases](publishing.md)
- [Performance Console](performance-console.md)
- [Real-Time Audio Guidance](realtime-audio.md)
- [Jamma Concepts and Glossary](glossary.md)
- [Loop Grid Editor](loop-grid-editor.md)
- [Multi-Device MIDI Trigger Rig Configuration](midi-trigger-mapping.md)
- [Ninjam Integration Guide](ninjam.md)
- [VS Code Tasks Starter](vscode-tasks.example.json)

## Project Structure

- `Jamma`: Application shell, startup, and top-level wiring.
- `JammaLib`: Engine, loop model, audio behavior, rendering/audio support layers, and domain-specific orchestration collaborators.
- `test/JammaLib_Tests`: Native GoogleTest coverage for engine/audio behavior.

## Where to start

| Task | Source owners | Native test files |
| --- | --- | --- |
| Negotiate an audio device | [AudioDevice](../JammaLib/src/audio/AudioDevice.cpp) | [AudioDeviceNegotiation_Tests](../test/JammaLib_Tests/src/audio/AudioDeviceNegotiation_Tests.cpp) |
| Change block processing or playback rate | [AudioHost](../JammaLib/src/audio/AudioHost.cpp), [PlaybackRate](../JammaLib/src/audio/PlaybackRate.cpp) | [AudioFlow_Tests](../test/JammaLib_Tests/src/audio/AudioFlow_Tests.cpp), [PlaybackRateIntegration_Tests](../test/JammaLib_Tests/src/audio/PlaybackRateIntegration_Tests.cpp) |
| Change the musical grid or remote sync | [Quantiser](../JammaLib/src/engine/Quantiser.cpp), [LocalTiming](../JammaLib/src/engine/LocalTiming.cpp), [NinjamTimingCoordinator](../JammaLib/src/ninjam/NinjamTimingCoordinator.cpp) | [Quantisation_Tests](../test/JammaLib_Tests/src/engine/Quantisation_Tests.cpp), [NinjamTimingIntegration_Tests](../test/JammaLib_Tests/src/ninjam/NinjamTimingIntegration_Tests.cpp) |
| Route trigger input or change recording actions | [TriggerInputQueue](../JammaLib/src/engine/TriggerInputQueue.cpp), [Trigger](../JammaLib/src/engine/Trigger.cpp), [StationTriggerActions](../JammaLib/src/engine/StationTriggerActions.cpp) | [Trigger_Tests](../test/JammaLib_Tests/src/engine/Trigger_Tests.cpp), [ManualTriggerRouting_Tests](../test/JammaLib_Tests/src/engine/ManualTriggerRouting_Tests.cpp) |
| Capture or overdub MIDI | [LoopTake](../JammaLib/src/engine/LoopTake.cpp), [MidiLoop](../JammaLib/src/midi/MidiLoop.cpp), [MidiOverdub](../JammaLib/src/midi/MidiOverdub.cpp) | [MidiLoopCapture_Tests](../test/JammaLib_Tests/src/midi/MidiLoopCapture_Tests.cpp), [MidiOverdub_Tests](../test/JammaLib_Tests/src/midi/MidiOverdub_Tests.cpp) |
| Edit or play MIDI automation | [MidiRouter](../JammaLib/src/midi/MidiRouter.cpp), [AutomationLane in MidiLoop](../JammaLib/src/midi/MidiLoop.cpp), [AutomationPlayback](../JammaLib/src/midi/AutomationPlayback.cpp) | [MidiAutomationLaneResolution_Tests](../test/JammaLib_Tests/src/midi/MidiAutomationLaneResolution_Tests.cpp), [StationMidiInstrument_Tests](../test/JammaLib_Tests/src/engine/StationMidiInstrument_Tests.cpp) |
| Load, route or publish a VST rack | [RackState](../JammaLib/src/vst/RackState.cpp), [ChildRackState](../JammaLib/src/vst/ChildRackState.cpp) | [VstRackLoad_Tests](../test/JammaLib_Tests/src/engine/VstRackLoad_Tests.cpp), [VstStaging_Tests](../test/JammaLib_Tests/src/engine/VstStaging_Tests.cpp) |
| Collect and publish hierarchy jobs | [GuiElement](../JammaLib/src/base/GuiElement.cpp), [Station](../JammaLib/src/engine/Station.cpp), [Scene](../JammaLib/src/engine/Scene.cpp) | [FlipBuffer_Tests](../test/JammaLib_Tests/src/engine/FlipBuffer_Tests.cpp), [VstStaging_Tests](../test/JammaLib_Tests/src/engine/VstStaging_Tests.cpp) |
| Change Scene hit testing, focus or loop editor routing | [Scene](../JammaLib/src/engine/Scene.cpp), [Workspace](../JammaLib/src/gui/Workspace.cpp) | [SceneInteraction_Tests](../test/JammaLib_Tests/src/engine/SceneInteraction_Tests.cpp) |
| Change selection or editing gestures | [Workspace](../JammaLib/src/gui/Workspace.cpp), [MuteMarquee](../JammaLib/src/gui/MuteMarquee.cpp), [QuantiserController](../JammaLib/src/gui/QuantiserController.cpp) | [SceneRoutingIntegration_Tests](../test/JammaLib_Tests/src/engine/SceneRoutingIntegration_Tests.cpp), [Quantisation_Tests](../test/JammaLib_Tests/src/engine/Quantisation_Tests.cpp) |
| Change frame or take rendering | [Window](../JammaLib/src/graphics/Window.cpp), [Compositor](../JammaLib/src/graphics/Compositor.cpp), [TakePresentation](../JammaLib/src/graphics/TakePresentation.cpp) | [Window_Tests](../test/JammaLib_Tests/src/graphics/Window_Tests.cpp), [CameraView_Tests](../test/JammaLib_Tests/src/graphics/CameraView_Tests.cpp) |
| Change cable picking or drawing | [CableInteraction](../JammaLib/src/gui/CableInteraction.cpp), [CableRenderer](../JammaLib/src/graphics/CableRenderer.cpp) | [CableInteraction_Tests](../test/JammaLib_Tests/src/gui/CableInteraction_Tests.cpp) |
| Save or restore a session | [SessionControl](../JammaLib/src/engine/SessionControl.cpp), [IoSessionExporter](../JammaLib/src/io/IoSessionExporter.cpp), [IoSessionLoader](../JammaLib/src/io/IoSessionLoader.cpp) | [IoSessionExporter_Tests](../test/JammaLib_Tests/src/io/IoSessionExporter_Tests.cpp), [JamFile_Tests](../test/JammaLib_Tests/src/io/JamFile_Tests.cpp), [NativeMidiSidecar_Tests](../test/JammaLib_Tests/src/io/NativeMidiSidecar_Tests.cpp) |
| Change console frame output or command sequencing | [ConsoleWindow](../Jamma/src/ConsoleWindow.cpp), [Main](../Jamma/src/Main.cpp) | [ConsoleWindow_Tests](../test/JammaLib_Tests/src/io/ConsoleWindow_Tests.cpp), [ConsoleSession_Tests](../test/JammaLib_Tests/src/io/ConsoleSession_Tests.cpp) |
| Trace diagnostics and file logging | [DiagnosticThread](../console/DiagnosticThread.h), [ConsoleCapture](../Jamma/src/ConsoleCapture.h), [StartupLog](../Jamma/src/StartupLog.h) | [DiagnosticRouting_Tests](../test/JammaLib_Tests/src/io/DiagnosticRouting_Tests.cpp) |

## Core Domain Model

The looping model is hierarchical:

- `Scene`: Session composition, subsystem lifecycle, and cross-subsystem coordination.
- `Station`: Top-level performance/mixing channel and coordination.
- `LoopTake`: A take/layer grouping within a station.
- `Loop`: Underlying sample data and playback/record behavior.

`Scene` coordinates these owners without taking over their audio-block,
per-entity, or persistence responsibilities. The [glossary](glossary.md)
defines the ownership boundaries and terms used throughout the codebase.

## High-Level Architecture

![Project architecture](diagrams/architecture.svg)

Notes:

- The app project (`Jamma`) should stay thin and delegate engine behavior to `JammaLib`.
- Tests target `JammaLib` behavior directly for fast feedback and minimal UI coupling.

## Audio Signal Flow

![Audio flow](diagrams/audio-flow.svg)

Capture path:

1. ADC input enters the mixer capture buffer.
2. Monitor and latency-compensated routing are applied.
3. Samples are written into `Station -> LoopTake -> Loop`.

Playback path:

1. Loop model reads/mixes content for output.
2. Audio data is accumulated through buffer/mixer stages.
3. Channel mixer sends final output to DAC.

