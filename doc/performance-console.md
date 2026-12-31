# Performance console

Jamma's command/log window is a native Windows window within `Jamma.exe`.
It needs no companion executable, Windows Terminal profile, or terminal host.
The main window renders its first frame before the console is created. With
`consoleautostart` enabled (the default), the console appears directly behind
Jamma's main window without changing focus or sinking below every other app.
Clicking it later activates it normally.

Set `consoleautostart` to `false` in Jamma's defaults JSON to start with the
console hidden. In the main Jamma window, **Ctrl+`** shows or hides it.
Closing the console also hides it, retaining its transcript and input until
Jamma exits. Jamma continues capturing output while the console is hidden.
The obsolete `consoleforceconhost` preference is ignored.
Output also reaches the continuous, rotated `run.log` beside the selected defaults
file, independently of window visibility and console overflow. Verbosity is
selected at each producer and applies equally to the file and console. See
[diagnostic sources, limits and ownership](diagnostics.md).

Type `/`, `/?`, or `/help` for the complete controls reference. General help is
immediate and works offline; it never refreshes the server directory. **F1** in
the console's input or transcript shows the same help and preserves the draft.
The window title keeps a brief help reminder visible.

| Command | Action |
| --- | --- |
| `/`, `/help`, `/?` | General help: commands, keys, modifiers, gestures and controls |
| `/ninjam`, `/n` | List public NINJAM servers and asynchronously refresh live metadata |
| `/connect <number>`, `/c <number>` | Connect using the number in the server list |
| `/disconnect`, `/d`, `/q`, `/quit`, `/exit` | Disconnect from NINJAM; keep Jamma open |
| Text without a leading `/` | Send chat to the current NINJAM server |

Command verbs are case-insensitive. Unknown commands suggest `/help` for controls
and `/ninjam` for servers. Commands execute on Jamma's app thread and use the
current session. Server refresh, connection and chat retain their network behavior.

The transcript uses severity and subsystem colors. Use the scroll bar, mouse
wheel, or native text navigation to browse history. Drag to select text,
double-click to select a word, and press **Ctrl+C** to copy. **Tab** moves
between transcript and input. Incoming output preserves selection and the
position of retained text while browsing; the view follows new output when
already at the bottom without a selection.

The input supports ordinary Windows caret editing, selection, **Ctrl+C**,
and **Ctrl+V**. **Enter** submits a single command. Input is limited to
4096 UTF-8 bytes; invalid text and multiline paste are rejected. Rejected
submissions retain the draft. Console keyboard navigation does not trigger
Jamma's global Insert/Page Up/Page Down performance actions.

The console uses dark grey surfaces and bright input/status text, with a dark
title bar and rounded outer corners where Windows supports them. Standard
window movement, resizing and close controls remain available.
The status row shows NINJAM connection state and the latest event/result.
The layout follows window size and DPI changes. History and capture are
bounded; capture overflow produces a visible loss notice. The transcript keeps
at most 2048 logical entries and 256 Ki UTF-16 units, trimming complete oldest
entries when either limit is reached. At most 32 entries are appended per main
loop iteration so bursts do not cause an unbounded UI update. Restarting Jamma
clears this in-memory history.

## Record the live output

In **Timing** settings, choose a **Recording mode**, then click **Record Output**.

- **Stereo performance** records DAC 1 and 2 with the routed live monitor mix.
- **All device channels** records every active DAC and mixes in the raw ADC channels with latency alignment. Extra ADC channels wrap across the available DAC channels.

Click **Stop Recording** and wait for the saved path in the recording status.
Recordings are floating-point WAV files in the Windows Music folder under
`Jamma/Recordings`.

## Performance controls reference

The same reference is available through `/help`. Main-window bindings depend on
focus: text entry, popups and the **E** editor consume their contextual input.
In particular, **F1 in the console means help**, while **F1–F9 in the performance
window operate mute groups**. Group shortcuts are disabled during text entry,
dialogs and loop editing. Insert/PageUp/PageDown are also monitored globally
outside the console; the loop editor consumes contextual key input.

| Main-window key | Action |
| --- | --- |
| **Ctrl+`** | Show/hide the console |
| **Ctrl+L** | Load a session with the file picker |
| **Ctrl+S** | Save a numbered session; choose a folder on first Save |
| **Ctrl+Shift+S** | Choose another Save folder; also **Alt-click Save** |
| **Ctrl+Z** | Undo the latest scene/control edit |
| **Tab**, no modifiers | Cycle front, top-down and station-interior camera views |
| **E**, no modifiers | Open the selected completed audio/MIDI loop; hover to disambiguate |
| **Space** | Tap tempo on press; hold the grid until release; works with Ctrl and in the editor, except text entry |
| **Reclock (Timing settings)** | Suspend remote follow and arm a new local master; request its BPM/BPI after activation |
| **Sync to server (Timing settings)** | Cancel local tempo intent and follow a fresh observation of current server timing |
| **Ctrl+Shift+E** | Open the first VST editor on that hovered target |
| Hold **`** or **numpad 0** | Reveal routing cables |
| **F1–F9** | Recall a mute group, or capture an empty slot |
| **Shift+F1–F9** | Store/overwrite a mute group |
| **Alt+F1–F9** | Clear a mute group |
| **Backspace**, no modifiers | Invert mute on selected takes. A selected frozen Station toggles its output mute and preserves the mix in its print. |
| **PageUp** / **PageDown** | Increase/decrease MIDI channel override, clamped from unchanged through 1–16 |
| Hold **PageUp+PageDown** | Reset MIDI channel override to unchanged |
| Hold **Insert** | Record MIDI/plugin automation while held |
| **Ctrl+Shift+L** | Toggle MIDI CC learn; move the desired CC |
| **Ctrl+Shift+W** | Wire the learned CC to the last touched VST parameter on the targeted MIDI loop's selected automation lane |
| **Ctrl+Shift+X** | Clear that automation lane |
| **Ctrl+Shift+[** / **Ctrl+Shift+]** | Previous/next automation lane, wrapping at the ends |

Mute group creation addresses visible slots and the next add position. On an
empty row, F1 captures the first group; F2–F9 do nothing. Digits continue through
normal routing to configured triggers. On either group row, click recalls or
stores, Shift-click overwrites and Alt-click clears. The **+** button captures
into the first empty slot. Selection groups use mouse controls.

### Selection and mouse/touch gestures

Choose station, take or loop depth in the Selection panel. Left-click selects;
Shift-left-click adds/removes. Left-drag across items paints add/remove based on
the first item's selection state. Middle-click a selected item to set the selected
local items at that depth to its next mute state. At Loop depth this affects
only audio Loops. A MIDI stream toggles its own take. Middle-drag paints the
first item's next mute state on just the items you cross. Shift-left-click a completed local take/loop sets
it as master when available.

On empty background, left-click clears selection, Alt-left-click selects all
local items at current depth, middle-click unmutes all and Alt-middle-click
mutes all. The last three commit on release without moving. Esc cancels them.
Middle-drag from empty background draws a mute marquee. At station depth it
includes stations. At take or loop depth it includes whole takes. Shrink the
rectangle to restore items it no longer covers, then release to keep the
remaining mutes. Esc or loss of pointer capture cancels and restores the
previous mute state.

Left-drag pans the camera; right-drag pans with inertia and coast. Wheel zooms
around the pointer, or changes field of view in station-interior view. Primary
touch taps/drags use the corresponding pointer controls supplied by Windows;
there is no separate pinch binding. Loop-editor gestures require a mouse.

Mixer selection follows the grabbed owner at the current depth. A selected
parent does not link a different depth. Collapsed local racks participate.
Remote racks, hover previews and stored groups awaiting recall do not.

Drag mixer faders to change gain. Double-left-click an input/output/overdub,
station/take/loop or monitor fader to reset to **unity (0 dB)**; Ctrl+Z undoes the
reset. A deliberate drag on the second press continues normal dragging.

Selected Station and take masters and selected audio Loop gains move together
in dB at their own depth. Each stops at its own limit. Reverse the drag to
recover the original mix. A stereo pair moves once and keeps its balance.
MIDI streams have no gain handle. Double-click sets the linked gains to unity.
Escape cancels the drag. Ctrl+Z restores the original owners together, even
after you change the selection. If a target was deleted or rebound, Ctrl+Z
skips that edit and tells you. Press Ctrl+Z again to reach the previous edit.

Use the arrow to the right of a master fader to show channel faders. Expanding
a Station hides the other Stations' controls, including their VST template
arrows. At LoopTake and Loop depth you can still adjust the other takes in
the same Station. Opening a router or the MIDI grid to the left of the master
temporarily hides the other takes' controls too.

In a rack router, drag between an input and output to toggle their connection.
Rack MIDI channel buttons choose allowed channels independently of the global
channel override.

Click panel handles to expand/collapse and Audio/MIDI/Timing/File to switch
settings. Wheel and scroll bars browse overflowing panels. Numeric fields accept
digits. Drag with the I-beam pointer to select text. Hold **Alt** for the
up/down pointer and drag vertically to adjust the value. Arrows/Home/End move
the caret, Shift selects, and Backspace/Delete remove text. Press **Enter** to
commit the number and leave the field. Click it again to resume editing.

Audio settings stay in the panel until you press **Apply changes** at the top.
The button turns bright gold when a change is ready. Switching tabs with pending edits
offers **Apply**, **Revert**, or **Stay**. Escape keeps the edits on the Audio tab.
When Manual latency needs a sample count, enter it before applying.
MIDI refresh and Save rig as default are explicit actions.

Station **+** buttons add at either end. At Station depth, Ctrl-click the bin
on a selected Station to review all selected local Stations together. Keep
at least one local Station. An unselected Station's bin acts on it alone.
A single empty Station is removed immediately. Otherwise review the names
and take counts before confirming. Removing Stations loses their settings,
cancels active recordings and leaves their triggers unbound. Surviving
bindings follow their Stations. There is no undo.
At take depth a Ctrl bin on a selected take asks once before ditching all
selected local takes across Stations, including their recordings and racks.
A bin on an unselected take affects only that take. Changing the selection
while confirming keeps the original targets. A changed recording or membership
can require fresh confirmation. At Loop depth use a numbered
audio bin or **M** for MIDI. Choose the device and channel when streams share
a ring. Clicking a selected Loop lists the selected audio and MIDI Loops
across Stations. Only the listed Loops are deleted, even in a stereo pair.
The dialog flags each take that loses its last Loop and disappears too.
Cancel or press Escape to keep it. Deletion cannot be undone. Finish recording
before editing part of a take. Disconnect custom feeds into a lane before
deleting it. Finish pending rack transfers first. If deletion would change
the width of a frozen print, unfreeze it first. A take effect that needs more
channels than would remain also blocks the edit. Audio lanes shared with
surviving take or stream instruments cannot be removed safely. Finish other recordings,
including Record Output, before deleting Loops or takes. During playback,
the change takes effect at an audio block boundary. If the audio engine is
busy, the whole request can be declined. Review the targets and retry.

Trigger **+** adds a trigger and **x** asks to delete it. Click input cards to
inspect full identities; Esc closes popups.

Hover sockets/cables or hold **`** to reveal routing. Left-drag a socket or cable
end to a compatible socket to wire/move it. Drop an existing end on empty space
to disconnect. Esc or right-click cancels the cable drag.

### Move Stations, takes and Triggers

Hold **Ctrl** for Stations and takes or **Alt** for Triggers. Drag the **:::**
grip with the left mouse button. Neighbours slide aside as you pass the halfway point. Hold at the viewport edge to scroll
or keep moving a group. Release to commit, even if you let go of the modifier first.
**Esc** cancels before release. **Ctrl+Z** undoes an accepted move while the
same items are still in place.

- Drag a local Station header left or right at any depth. At Station depth,
  grabbing a selected Station moves all selected local Stations together.
- At LoopTake depth, drag a take up or down. A selected take moves with its
  selected siblings in that Station. The bottom slot is first. Moving a take
  preserves recording order, the latest overdub source and frozen audio.
- Drag a Trigger card up or down in the right rail. A selected card moves
  with the other cards highlighted by Manual selection. Wait for the rig
  edit to finish before moving another card. Jamma rejects a move if changing
  card priority would displace a live monitor at any supported input channel
  count, even while the audio device is disconnected. It also rejects moves
  that change the release key for a shared Manual control. Jamma processes
  simultaneous Trigger actions in ascending Trigger ID order, including after
  saving and reopening the rig.

An unselected grip moves just that item. Selection stays intact. Gaps between
selected items close at an edge and reopen if you reverse the same drag.
Remote Stations and individual Loops have no grips.

Release held Trigger controls and finish any recording or overdub before
moving Stations or Trigger cards. If you start a capture as the move is being
applied, the move can be cancelled so the capture can continue.

**Save session** stores Station and take order in the JAM. **Save Rig** or
**Save Rig As** stores Trigger card order. Save both after moving both kinds.
Releasing a grip does not write either file.

### Station VST rack and live MIDI

The Station VST stack sits below its master fader. Click **+** to append an
installed 64-bit VST2/VST3 plugin, or click a loaded slot to toggle its editor.
A failed saved slot remains in place with its state; click it to choose a
replacement for that slot. Cancelling the picker leaves the rack unchanged.
Alt-click a content slot to remove it immediately, including a pending load;
the surviving slots keep their identities and state. The bottom **+** remains.
Long stacks scroll within the rack.

The MIDI channel grid (revealed by toggling the expander button to the left of the master fader) controls the MIDI channels that a station listens to for live MIDI sources, and how they are wired. Also affects recorded MIDI playback
when no separate recorded output route is set. Enabled unwired
channels broadcast to eligible plugins; cables select explicit destinations,
including many channels to one plugin or one channel to several plugins.
Switching a channel off clears its explicit live cables; switching it back on
restores Broadcast. Explicit recorded output routes still take precedence over
the channel cables.

Drag channel sockets or plugin input sockets to connect them. The usual cable
move/disconnect/cancel gestures apply. Hover a socket, cable or collapsed MIDI grid
button, or hold **`**, to reveal connections. Collapsed and scrolled endpoints
retain their logical identities; expand the channels or scroll the slot into
view to edit its socket. Removing or losing a plugin preserves its explicit
unavailable targets, so a missing plugin never silently enables Broadcast.
Disconnecting the final valid explicit target restores Broadcast; Alt-click a
channel socket to explicitly clear that channel's cables and restore Broadcast.

Station racks sum instruments into the Station audio and process effects in order:
`instrument A, instrument B, reverb` gives `reverb(A + B)`, while
`instrument A, reverb, instrument B` gives `reverb(A) + B`. Take and Loop
effects retain their serial policy.

Each Station supports 32 slots and up to 512 live channel/plugin links.
**Rack info / Rack paused** explains rejected edits or a suspended rack.
Over-limit or malformed imports preserve their saved entries and cables while
inactive. Use the page arrows and Alt-remove unwanted entries, then **Resume**;
**Clear MIDI** explicitly discards all saved live cables after confirmation.
Plugin state and recorded routes remain separate from that recovery action.

### Timing, channel override and triggers

Hold Ctrl outside text entry and the E editor to show **SHFT/DIV** handles, then
drag to change offset/subdivision. Selected targets at the current depth win,
then the hovered target, then global fallback. Targets stay captured during the
gesture. Release the pointer to finish; Esc cancels capture but keeps settings
already applied. See [Overlay controls](overlay-controls.md) for scope details.

Timing **Off** disables MIDI quantisation, **Mixed** uses local choices and
**All** enables it. Subdivision fractions use local grain or the remote NINJAM
beat. Tap tempo and Metronome are separate controls. In a tempo prompt,
**Follow server** accepts remote tempo; **Cancel/Esc** chooses Stay local.

MIDI settings contain **16 channel override toggles (1–16)**. Select one to force
that channel, or click the active toggle off. **All off means unchanged input
channels (pass-through)**. PageUp/PageDown use the same override state.

Activate/Ditch keyboard, MIDI and serial bindings are **configurable in the rig**;
there is no universal record key. Trigger cards provide Activate/Ditch controls.
Activate starts/ends recording. Hold Ditch then Activate to start/end overdub.
During overdub, hold Activate to punch in and release to punch out. Ditch
press/release discards the relevant take/recording state.

Shift-left-drag the trigger's output socket onto a completed take in that
trigger's station. Release on the take to use it as the source for the next
overdub. Esc cancels the drag. Shift-right-click the same output socket to
clear the choice and return to the latest eligible take. Keep Ctrl and Alt
released when starting either gesture.

### Loop editors

Select a completed, non-empty take/loop and press **E** or its editor button.
Hover disambiguates several selected loops. Esc closes. **Ctrl+Z** undoes and
**Ctrl+Shift+Z** redoes loop edits. Release commits an edit; capture loss or a
changed target cancels unfinished previews.

For MIDI, left-drag paints notes or erases occupied coverage on the active grid.
With quantisation off, click empty space to add or drag to set duration; click a
note to delete it, drag its body to move, or drag an edge to trim. Right-drag a note changes velocity; right-drag empty MIDI grid
pans pitch vertically and zooms horizontally. Ctrl-left-drag a note moves by grid
cells/semitones; Ctrl-left-drag on empty MIDI grid has no action. Start a left/right
drag off the MIDI grid to orbit. Wheel scrolls pitch and
Shift-wheel zooms it. **CHANNEL** accepts a typed 1–16 plus Enter or vertical
dragging to choose a wired layer. See [Loop grid editor](loop-grid-editor.md).

For the audio spectral surface, left-drag boosts and right-drag cuts.
Alt-left-drag sweeps a broadband band. Wheel changes brush size, Alt-wheel changes
band width, Shift-wheel zooms frequency and Alt-Shift-wheel zooms time.
Shift-left-drag pans time/frequency; Shift-right-drag zooms both axes. Start a
drag off the surface to orbit. Ctrl pointer/wheel gestures are reserved.

### Session controls

Jam and Rig Save and Save As remain available for empty sessions. Save uses the
current destination or asks for one; Save As always asks. A busy operation or
capture reports a reason to retry. Set as Default remains a separate action.

Reset All in Session settings asks for confirmation, disconnects NINJAM, discards
all takes, clears timing and restores mixer faders to 0 dB. Stations, rig/device
configuration, station routing and station plugins remain. The next Jam Save
asks for a destination; the Rig destination remains. Cancel leaves the session
unchanged. Reclock is in Timing settings.
