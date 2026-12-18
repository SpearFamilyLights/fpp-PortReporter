# fpp-PortReporter

An FPP plugin for capes that measure the current of each pixel string port.
Once a second it publishes, for every port, the measured current next to the
summed colour levels FPP is sending to that port, over the MQTT connection
already set up in FPP. A program on your network can compare the two and spot
a string that draws the wrong current for what it is showing: a string that
has power but no data, a string that went dark, a section that dropped off.

The plugin reports. It decides nothing, raises no alarm by itself, and never
switches a port off. **You need something on the other end** that subscribes to
the messages and judges them; this repository holds the plugin and the message
format ([docs/MQTT-CONTRACT.md](docs/MQTT-CONTRACT.md)), not a receiver.

## What it needs

- FPP 10.4 or later.
- A BeagleBone 64 platform (PocketBeagle 2) with a cape whose ports have
  current sensors that FPP reads. It was written and run on Kulp K8-Max and
  K32-Max capes. On another platform FPP's Plugin Manager lists it as not
  compatible; it has not been tried there.
- FPP's MQTT set up (FPP Settings, MQTT). The plugin uses that connection and
  holds no broker address or password of its own.

## Install

In FPP: Content Setup, Plugin Manager. Find **Port Reporter** in the list, or
paste this address into the box at the top and press Get Plugin Info:

```
https://raw.githubusercontent.com/SpearFamilyLights/fpp-PortReporter/main/pluginInfo.json
```

FPP downloads the plugin, builds it on the box (one to three minutes on a
PocketBeagle 2; do it when nothing is playing) and loads it. No restart is
needed.

Then open Status/Control, Port Reporter and type a **board id**: the name the
receiving program will know this box by, such as `roof-north`. Nothing is
published until a board id is set.

## Settings

Stored by FPP in `config/plugin.fpp-PortReporter`. A change applies within a
second, with no restart.

| Setting | Default | |
|---|---|---|
| `Enabled` | 1 | Off stops the messages and clears the two retained ones from the broker, if the box is connected to it at that moment. |
| `BoardId` | empty | Required. Lower case letters, digits and single hyphens, 48 characters at most. The only identity the plugin sends. |
| `TopicPrefix` | `portreporter` | Words like the board id, joined by `/`. |
| `WindowMs` | 1000 | One `ports` message per window. 250 to 10000. |
| `SampleMs` | 50 | How often the currents are read. 20 to 1000. |

## What it publishes

Three topics under `<prefix>/<board id>/`, all JSON. The full format, field by
field, with examples: [docs/MQTT-CONTRACT.md](docs/MQTT-CONTRACT.md).

| Topic | When | What |
|---|---|---|
| `ports` | every window, QoS 0 | per port: mean, lowest and highest current, the sums of red, green, blue and of each pixel's brightest channel as they go on the wire, the port's on and fuse state; and which frames of which sequence file the window covers |
| `config` | at start and on change, retained | pixels per port, sensor groups, FPP version, cape name, the window and sample settings |
| `files` | at start and when the folder changes, retained | the sequence files on the box: name, size, time, frames, step, and the render id from each file's header |

A model that works as a start, per port, with the coefficients fitted from a
few minutes of messages:

```
mA = idle x pixels + kR x r + kG x g + kB x b + kM x mx
```

If your broker limits what each user may publish, the user FPP logs in with
needs write access to those three topics. For Mosquitto, in the ACL file:

```
user <the user FPP logs in with>
topic write portreporter/+/ports
topic write portreporter/+/config
topic write portreporter/+/files
```

No host name, address or serial number is in any message.

## Uninstall

Uninstalling from the Plugin Manager removes the settings file and asks FPP to
clear the two retained messages from the broker (a receiver following the
message format takes that as "forget this box"). A **Reinstall** keeps both, so
the box comes back under the same board id.

## What runs on the board

| Where | What | Cost |
|---|---|---|
| FPP's output thread, per frame | For each reported port, add up the R, G and B values that go on the wire, and the largest of the three for each pixel. Table lookups, adds and two compares a pixel; no waiting, no I/O. Then ask FPP which sequence file and frame this is and whether an effect, an overlay model, bridge input or the tester is on: a copy of the file name and a handful of reads from FPP's memory. | About 50,000 lookups per frame on a full K32-Max. On a PC's processor the loop takes 12 millionths of a second for 16,800 pixels; it has not been timed on a board. |
| One low-priority thread | Read the port currents (every 50 ms by default), pair each reading with the frame that was on the wire, publish once per window. Once each time a sequence starts, read the 32-byte header of the file FPP is playing, for the render id. Once a second, look at the names, sizes and times in the box's sequence folder, and read the 32-byte header of each file that is new or changed. | One sensor read per sample, and one more per window for the ports' on and fuse states. On a cape with two sensor groups also one switch of the sensor mux every three reads. The thread slows down by itself so that its reads never take more than a quarter of the time. |

Nothing else: no files written, no HTTP routes, no commands, no listener.

**The files the plugin opens**, all on its own box and read only:

- FPP's pixel string configuration and output processor configuration, to
  know which channels each port drives.
- In the box's sequence folder, the first 32 bytes (the fixed header) of the
  sequence FPP is playing, once per start, and of each `.fseq` file once after
  it is new or has changed. No frame data is read, no symbolic link is
  followed and no file is locked.

## Tested on

- Kulp K8-Max and K32-Max on PocketBeagle 2, FPP 10.4: in use on the ten boxes
  of one show since 12 December 2026.
- The logic is unit-tested against a simulated board (`make -C test`), also
  under the address, undefined-behaviour and thread sanitizers.

## Layout

```
src/PortReporterPlugin.cpp   the only file that touches FPP: hook, settings, FPP calls
src/PortMap.*                string config -> channels per port, FPP's brightness table, sums
src/FrameSums.*              lock-free ring of per-frame sums; which frame was on the wire when;
                             which sequence file and frame each one was
src/CurrentReader.*          the reader thread: sensor scan, pairing, windows, publishing
src/Payload.*                the three messages as text
src/SeqFile.*                the 32 header bytes of a sequence file: render id, frames, step
src/SeqFolder.*              the box's sequence folder: which files, and which changed
src/BoardIO.h                what the reader needs from FPP, so tests can fake it
scripts/                     FPP's install and uninstall hooks
settings.php, menu.inc       the settings page and its menu entry
test/                        unit tests, no FPP needed
tools/                       PowerShell scripts for bench calibration and sensor captures
docs/MQTT-CONTRACT.md        the message format, for whoever writes the receiver
```

## Bench tools

PowerShell scripts in `tools/`, run on a PC against a board's web API. None of
them needs the plugin on the board. They write to `captures/` in this
repository (not in git) unless told otherwise, under a name with the time in
it, and never write the board's address.

| Script | What it does |
|---|---|
| `curve-sweep.ps1` | For a bench board with known strings: every port in turn, dark, then each colour alone (and white, with `-Colors R,G,B,W`) from 5 % to 100 % in 5 % steps, then two colours at once, reading the port currents as fast as the board answers. Gives one row per reading and one row per step, each with the `r`, `g`, `b`, `mx` sums the plugin would send for that fill; what one pixel of each type draws (idle, and red, green, blue alone at full); whether white is the sum of the colours; and whether a mixed colour draws by its brightest channel or by the sum. |
| `bench-sweep.ps1` | One port, a few levels, and it asks for a bench meter's reading at each step: checks the board's sensor against a meter. |
| `poll-ports.ps1` | Reads the port currents at a fixed rate and changes nothing: noise on a static colour, and what a sensor read costs. |

`curve-sweep.ps1` and `bench-sweep.ps1` take over the outputs through FPP's
Display Testing, so they refuse a board that is playing.

## Tests

On any Linux with `g++` and `make` (WSL works):

```
make -C test
make -C test SAN=-fsanitize=address,undefined
make -C test SAN=-fsanitize=thread
```

A run with another `SAN` builds the test program again by itself.

## Things FPP does that the code depends on

Read from FPP 10.4's source, and compared with 10.6's.

- The output loop sends frame k-1, then runs the plugin hooks on frame k. So
  the wire carries the frame before the newest hook
  (`channeloutputthread.cpp`). With channel data coming in over the network
  (`hasBridgeData()`) it runs the hooks on frame k and sends frame k straight
  after, and the plugin pairs with the newest hook.
- FPP calls the hook from one thread at a time
  (`PluginManager::modifyChannelData` holds a lock): its output thread, or
  another thread when it sends a blank frame itself.
- The plugin declares `FPP_PLUGIN_SUPPORTS_UNLOAD`: FPP unloads and loads it
  without restarting fppd, on install, update and uninstall, and a library
  built again in between is the one that loads
  (`PluginManager::loadSHLIBPlugin`). Nothing of the plugin outlives an
  unload: one thread, joined; no commands, routes or callbacks registered.
- After an FPP OS upgrade fppd does not load a native plugin until it has
  been built again against the new FPP: FPP's "Reinstall All Plugins" does
  that.
- The hook sees channel data before per-string brightness and gamma; the
  plugin applies the same table FPP does (`BrightnessLUTCache::get`).
- `OutputMonitor::GetPortCurrentValues()` returns one value per port FPP
  knows, in port order, and nothing useful for ports outside the locked
  sensor group.
- With a sensor group locked, the fourth sensor pass after FPP last changed
  group returns the third pass's values again (`MuxSensorSource::update`),
  and FPP starts that count again only when the group really changes
  (`MuxSensorSource::lockToGroup`). The reader therefore reads three times
  per lock, then moves to the next group, and when it takes the mux it goes
  by way of the other group. Passes that something else on the box makes
  also count: with FPP's Port Status page open, one of the reader's samples
  now and then repeats values at most one sample old.
- FPP's pixel count test (output test type 999) drives the sensor mux itself
  and hands it back when it ends. While any output-level test runs, the
  reader does not read and reports `test` = 2; it hands the mux back to FPP
  for the length of the test, except during the pixel count, where it leaves
  the mux alone.
- After reading a frame from the sequence file, the output thread sets
  `Sequence::m_seqMSElapsed` to frame index x step time and then runs the
  hooks; when it sends a frame again it leaves the value alone
  (`Sequence::ReadSequenceData`). `m_seqMSDuration` is frames x step time.
  The plugin reads both as members, not through functions, and FPP does not
  promise to keep its members in place. The plugin is built on the box
  against the FPP that is there, and FPP builds it again after an FPP update,
  which keeps the two in step.
- FPP applies, in this order before the hook: bridge input, effects, overlay
  models, the channel tester (`Sequence::ProcessSequenceData`). `ov` reports
  which of them were on.
- FPP opens a sequence as `<media>/sequences/<name>`; on a remote it takes
  the box's own `<name>-<host name>.fseq` or `<name>_<host name>.fseq` beside
  it when there is one, and `fallback.fseq` when the named file is missing
  (`Sequence::OpenSequenceFile`, `CheckForHostSpecificFile`). The plugin
  finds the file for the render id the same way. The id is header bytes 24 to
  31, little endian, in a version 2 file; the frame count is bytes 14 to 17
  and the step time byte 18 (`FSEQFile.cpp`).

## Licence

GPL-2.0. See [LICENSE](LICENSE).
