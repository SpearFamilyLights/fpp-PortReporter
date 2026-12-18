# Port Reporter MQTT contract, version 1

What the `fpp-PortReporter` plugin publishes, for whoever builds the program
that receives it (called the receiver here).

`v` is 1 in every message. Fields were added to version 1 after its first
build: `mx`, then `ov`, `fseq` and `g`, then the `files` message. All of them
are optional and a receiver ignores keys it does not know, so `v` stayed 1.
Where an older build does not send a field, the field's row says so.

The plugin produces exactly these messages in its unit tests against a
simulated board, and real boards (Kulp K8-Max and K32-Max on FPP 10.4) have
published them since December 2026. Treat the field list as settled and the
notes on timing and noise as expectations.

## Who does what

The plugin measures and reports. Everything else is the receiver's.

| Where | What it does |
|---|---|
| **Each controller box** (this plugin, inside fppd) | Measures and reports, nothing more. Per frame it adds up each port's red, green and blue, and each pixel's brightest channel; about 20 times a second it reads the port currents; once per window it publishes the averages. It keeps no history, fits no model, and never decides that anything is wrong. The boards have to stay light. |
| **The broker** | Carries the messages. |
| **The receiver** | Everything else: subscribes to `<prefix>/#`; keeps the per-port history; fits each port's model (`idle`, `kR`, `kG`, `kB`, `kM`) from that history; filters; compares each window with the model; decides the faults listed under "Faults to report". |

This document is the hand-over between the first row and the third.

## Where the messages go

The plugin publishes on the MQTT connection FPP itself is configured with,
under a prefix set on its page (`portreporter` unless changed):

| Topic | When | QoS | Retained |
|---|---|---|---|
| `<prefix>/<board>/ports` | once per window (1 s by default) | 0 | no |
| `<prefix>/<board>/config` | at start, when its text changes (the string config, the plugin's timings, FPP's version, the cape, the sensor groups), when the broker connection comes back, and every 5 minutes | 1 | yes |
| `<prefix>/<board>/files` | a few seconds after start, a few seconds after the box's sequence folder changes, when the broker connection comes back, and every 5 minutes | 1 | yes |

A broker that limits what each user may write has to allow the three topics
for the user FPP logs in with. In a Mosquitto ACL file:

```
user <the user FPP logs in with>
topic write portreporter/+/ports
topic write portreporter/+/config
topic write portreporter/+/files
```

A message on a topic the ACL does not allow is dropped by the broker and
nothing else happens: no error on the box, no disconnect (Mosquitto 2.0.22,
read in its source), and the other topics go on as before. Once the line is
there a retained message arrives with its next repeat, within 5 minutes,
without touching the boxes.

`<board>` is set on the plugin's page on each box: the name the receiver
knows the box by, for example `roof-north`. It is the only identity anywhere:
no payload or topic carries a host name, an address or a serial number, and
the plugin refuses an id that is not lower case letters, digits and single
hyphens, 48 characters at most.

`<prefix>` is one or more words of that same kind joined by `/`, 64
characters at most. The plugin publishes nothing while the board id or the
prefix is not valid.

## `ports`

```json
{"v":1,"seq":18342,"ts":1796850000123,"win":1000,"cfg":"9f3a1c2e","frames":40,"test":0,"rd":6.2,"ov":0,
 "fseq":{"name":"Carol_of_the_Bells.fseq","id":"1797025432191000","nf":9381,"st":25,"f0":1200,"f1":1239,
         "sf":[[-1,1,3,5,7,9,11,13,15,17,19,21,23,25,27,29,31,33,35,37]]},
 "ports":[
  {"p":1,"on":1,"ok":1,"n":20,"ma":1568.2,"r":41250,"g":38811,"b":20165,"mx":58730.4},
  {"p":2,"on":0,"ok":1,"n":20,"ma":0,"r":0,"g":0,"b":0,"mx":0},
  {"p":3,"on":1,"ok":1,"n":0}
 ]}
```

Top level:

| Field | Meaning |
|---|---|
| `v` | Contract version, 1. |
| `seq` | Starts at 1 when the plugin starts and goes up by one per window, whether or not the message could be sent. A gap means lost messages; a drop back to 1 means the plugin restarted. |
| `ts` | The board's clock at the end of the window, Unix milliseconds. Board clocks drift: judge freshness by when the message arrives. |
| `win` | Length of this window in milliseconds, as measured. Normally the `win` setting in `config`. Windows end on a fixed beat, so after a pass that ran late one window is longer and the next can be shorter, never under half the setting. Longer than one and a half times the setting only when the box itself stood still that long. |
| `cfg` | Eight hex digits identifying the string config the sums were made with. Matches `cfg` in the `config` message. |
| `frames` | Frames FPP output during the window. 0 means the output is idle. It is also 0 while the box reports no ports at all, and in the window in which the string config changed it counts only the frames after the change. |
| `test` | 0 normal. 1: an FPP Display Testing pattern is running; the sums include it and the message is as good as any other. 2: an output-level test (pixel count, port number) is running; the driver draws those itself, so skip the message. |
| `rd` | Milliseconds one read of the port currents took, averaged over the window. Left out when nothing was read. A health number, not needed by the model. |
| `ov` | What else FPP had mixed into the frames besides the sequence, as a sum of: 1 an FPP effect was running, 2 a pixel overlay model was active, 4 channel data was coming in over the network (bridge input), 8 FPP's channel tester was on. Taken over the frames handed to the plugin in the window and the frames its samples were paired with. 0: none of them. With anything else, the sums may not be what the file holds. A build before 2026-12-13 does not send it. |
| `fseq` | Which frames of which sequence file the window covers: see "`fseq`" below. Left out unless the whole window is one unbroken run of one file. A build before 2026-12-13 never sends it. |
| `ports` | One entry for every port that has pixels and a current sensor, in port order, every window. |

Per port:

| Field | Meaning |
|---|---|
| `p` | FPP's port number, counting from 1, as FPP's UI shows it ("Port 12" is 12). Only ports with their own current sensor appear: 1 to 8 on a K8-Max, 1 to 32 on a K32-Max. |
| `on` | 1 if the port's enable pin is on, 0 if off. Left out on a board with no enable pin. |
| `ok` | 1 if the eFuse is good, 0 if tripped. Left out on a board with no fuse pin. |
| `n` | Number of current samples behind the numbers below. 0 means no reading this window, and the fields below are left out. |
| `ma` | Mean port current over the `n` samples, in mA, one decimal. |
| `r`, `g`, `b` | For each of the same `n` sample instants, the sum over the port's pixels of that colour's value on the wire (0 to 255 per pixel, after FPP's brightness and gamma); then the mean of those `n` sums. Left out, with `ma` still present, while the plugin has no frame to pair with: before the first frame after it starts, or after a string config change. |
| `mx` | For each of the same `n` sample instants, the sum over the port's pixels of the largest of that pixel's three colour values on the wire; then the mean of those `n` sums. Same pixels, instants, scale and rounding as `r`, `g`, `b`, and present exactly when they are. Colour order does not matter. Always `max(r, g, b) <= mx <= min(r + g + b, 255 * px)`, give or take the one-decimal rounding. A plugin built before 2026-12-11 does not send it. |

Because `ma` and `r`, `g`, `b`, `mx` are means over the same instants, a model
that is linear in the four sums holds for the means exactly:

```
ma ≈ idle × (px + nul) + kR × r + kG × g + kB × b + kM × mx
```

`px` and `nul` come from the `config` message. Null pixels are on the wire
and always dark, so they draw idle current only, and add 0 to all four sums.

### `fseq`

Everything in it except `id` comes from what FPP holds in memory about the
sequence it is playing. `id` is read from the header of the box's own copy of
the file, once each time a sequence starts (see "The render id").

| Field | Meaning | Bounds |
|---|---|---|
| `name` | The file FPP on the box is playing, as FPP names it there: the file name with its `.fseq`, no folder. If the box does not have the file the player named, FPP plays the box's `fallback.fseq` when there is one, and that is the name here. | 1 to 200 bytes of UTF-8, no `/`, no control characters |
| `id` | The render id of the box's own copy of that file: the 64-bit number in the file's header, as decimal digits in a string. It is the value FPP's `GET /api/sequence/<name>/meta` on that box gives as `ID`. The same in every window of one run. Left out when it could not be read; the rest of `fseq` is still sent. | a string of 1 to 20 digits, 0 to 18446744073709551615, no leading zeros (it does not fit a JSON number) |
| `nf` | Frames in the box's copy of the file, as FPP counts them while it plays. For a whole file that is the header's count, the `nf` of that file in `files`. For an uncompressed file that is cut short FPP counts only the frames that are there; `id` is then left out. | 1 or more |
| `st` | The file's step time in ms. | 1 to 255 |
| `f0`, `f1` | Index in the file, counting from 0, of the first and of the last frame FPP handed to the plugin during the window. These are the frames `frames` counts. | 0 <= `f0` <= `f1` <= `nf` - 1 |
| `sf` | One list per sensor group: `groups` lists, and list number `g` belongs to the ports with that `g` in `config` (on a one-group board the one list belongs to every port). A list has one entry per current sample of its group, in time order: the frame that sample was paired with, as its index minus `f0`. | each entry at most `f1` - `f0`; below 0 only for a frame handed over before the window began, which is -1 or -2 unless frames were skipped just there; `f0` + entry is never below 0; never going down within a list; a list can be empty |

Reading it:

- **`f1 - f0 + 1` against `frames`.** Equal: every frame from `f0` to `f1`
  was output once. Larger: frames were skipped (a remote skips forward to
  keep up with the player). Smaller: a frame was sent more than once (FPP did
  not get the next one read in time, or the sequence is paused). Inside a
  window with `fseq` the index never goes back.
- **A port's numbers come from its list, not from every frame.** For a port
  in group `g`, `n` is the length of `sf[g]`, and its `r`, `g`, `b`, `mx` are
  the means, over the entries `e` of that list, of the port's four sums of
  frame `f0 + e`; `ma` is the mean of the currents measured at those same
  instants. With samples every 50 ms and frames every 25 ms that is 20 of a
  window's 40 frames on a one-group board, and about 10 per group on a
  two-group board.
- **Entries can be below 0.** A frame reaches the pixels one step after FPP
  hands it to the plugin, so a sample early in a window sees a frame handed
  over before the window began. That frame belongs to the same run, and
  `f0` + entry is its index: `f0 - 1` when a frame of this window had been
  handed over by the time of the sample, `f0 - 2` when none had yet.
- **With bridge input (`ov` has 4) the order is another.** FPP then hands a
  frame to the plugin and sends that same frame straight after, and the
  plugin pairs a sample with the newest frame handed over. A build before
  the review of 2026-12-13 paired it with the frame before that one, one
  frame early, in those windows only.
- **A port whose `n` is lower than its list's length** had a current reading
  that was not a number at some samples, and which ones is not recorded. Do
  not compare that port with the file for that window. It is not expected to
  happen.

`fseq` is left out when any of these holds for the window:

- `frames` is 0 (the output is idle).
- A frame handed over in the window, or paired with one of its samples, has
  no position: no sequence was playing, or it is the first frame after a
  sequence started, the file changed, the same file started again or the
  position went back. (For that one frame FPP's position can be a frame ahead
  of the data; from the next frame on they agree.)
- Its frames come from two runs: a song change, a restart, a jump back. A
  jump forward in the same file is not a new run; it shows as skipped frames.
- `test` is not 0, or the tester was on for any of its frames (`ov` has 8).
- The string config changed during the window.
- The plugin did not see every frame. It looks at each sample, and FPP's last
  15 frames are kept, so this happens only with a `sample` setting of more
  than about 350 ms (at 40 frames a second) or with very slow sensor reads.
- The file name is not fit to send (not valid UTF-8, over 200 bytes, or with
  a control character in it).
- The run ended between the window's last frame and the moment the plugin
  looked its name up, a few milliseconds later.

So the first window of every song has no `fseq`; expect it from the second
window on, or from the third when the song started within two frames of a
window's end. An effect, an overlay model or bridge input does not take `fseq`
away: `ov` says they were there. A file whose id cannot be read does not take
`fseq` away either: only `id` is missing then.

### Why `mx`

The bench sweep of 2026-12-11 (a K8-Max, brightness 100, gamma 1.0, one port
and one colour at a time in 5 % steps, then white) measured three pixel types:

| Pixel | Level against current | White (all three at a level) against one colour at that level |
|---|---|---|
| Two makes of 12 mm bullet pixel, 6 ports | a straight line | the same current as one colour alone, at every level |
| Seed pixels, 1 port | a straight line | red + green + blue added up, at every level |

So a 12 mm pixel draws by its brightest channel (`kM` carries it, `kR`, `kG`,
`kB` come out near 0) and a seed pixel draws by the sum (`kR`, `kG`, `kB`
carry it, `kM` comes out near 0). One model with four sums covers both, and
the fit says which kind a port has.

Measured so far: single colours and white only. That a 12 mm pixel with
unequal colours (red at 100 % with green at 50 %) draws what its brightest
channel alone would is the expected reading, not a measured one; the sweep
script's mixed-colour steps are there to check it.

## `config`

```json
{"v":1,"cfg":"9f3a1c2e","fpp":"10.4","cape":"K32-Max","groups":2,"win":1000,"sample":50,"proc":0,
 "ports":[{"p":1,"px":600,"nul":0,"g":0},{"p":2,"px":800,"nul":0,"g":1}]}
```

| Field | Meaning |
|---|---|
| `cfg` | The same hash as in `ports`. It changes when a reported port's channels, pixel count, grouping, null pixels, brightness or gamma change. |
| `fpp` | FPP version string. |
| `cape` | FPP's name for the cape, for example `K8-Max`. |
| `groups` | Current-sensor groups: 1 when every port is read on every sample, 2 when the cape switches its sensors between two halves of the ports. |
| `win`, `sample` | The plugin's window and sample interval settings, in ms. |
| `proc` | Number of active FPP output processors on the box. The sums are taken before the output processors run, so with `proc` above 0 they may not match the wire: expect nothing from `r`, `g`, `b`, `mx` on that box. The count covers every active processor, including one that touches none of the reported ports' channels. |
| `ports[].p` | Port number. |
| `ports[].px` | Pixels that get data on that port, over all its strings. |
| `ports[].nul` | Null pixels on that port. |
| `ports[].g` | The port's sensor group, 0 to `groups` - 1: the number of its list in `fseq.sf`. Sent only when `groups` is above 1, so a one-group board's `config` is unchanged. Not part of the `cfg` hash. A build before 2026-12-13 does not send it. |

An empty retained message on this topic means the plugin was switched off or
the box was given a new id or topic prefix: forget the board. The plugin can
send it only while the box is connected to the broker: switched off while the
broker is away, the old retained message stays.

A string config that is there but cannot be read (FPP's UI caught in the
middle of saving it) changes nothing: the plugin keeps reporting the ports it
has and reads the file again a window later. Only a box with no ports from
the start sends `ports: []`.

## `files`

The box's own sequence files, sent again within seconds of a change. A
receiver that keeps a copy of each box's files, fetched from the box while the
show is idle, learns from it at once which copies are out of date, without
asking each box's `/meta`.

```json
{"v":1,"files":[
 {"name":"BarsTest.fseq","id":"1795676583645000","nf":1200,"st":25,"bytes":412345,"mt":1796900000},
 {"name":"Carol_of_the_Bells.fseq","id":"1797025432191000","nf":9381,"st":25,"bytes":70512345,"mt":1797025500},
 {"name":"old one.fseq","bytes":123456,"mt":1760000000}]}
```

| Field | Meaning |
|---|---|
| `v` | 1. |
| `files` | One entry per listed file, ordered by name (byte order). `[]` when the folder has none: that is a box with no files, not "forget". A folder that cannot be opened (media not mounted) is not an empty one: the plugin then sends nothing, and the list that last went out stays. |
| `files[].name` | The plain file name, extension included: the same text `fseq.name` gives while that file plays, and a name `GET /api/sequence/<name>` serves. 1 to 200 bytes of valid UTF-8, no control characters. |
| `files[].id` | The render id, by `fseq.id`'s rules: bytes 24 to 31 of the header, little endian, a string of 1 to 20 digits; `"0"` is sent as it is. |
| `files[].nf`, `files[].st` | Frames (bytes 14 to 17) and step time in ms (byte 18) from the header. Unlike FPP, the plugin sends a step time of 0 as 0. |
| `files[].bytes` | The file's size. |
| `files[].mt` | The file's modification time, seconds since 1970 by the box's clock. Only good for telling that a file was written again; the boxes' clocks are not checked against anything. |
| `files[].alt` | 1, and otherwise absent: this box has its own copy beside this file (`<name>-<host name>.fseq` or `<name>_<host name>.fseq`) and, being a remote, plays that copy when asked for this name. The entry still describes the plain file, which is what `GET /api/sequence/<name>` serves, so for this name the download is not what is on the wire, and `fseq.id` in `ports` will be the copy's id, not this one. |
| `cut` | Absent when the list is whole. Otherwise the number of `*.fseq` names in the folder that are not in the list, for any of the reasons below. For those, ask the box as before. |

`id`, `nf` and `st` come together or not at all. They are left out, and the
entry stays with `name`, `bytes` and `mt`, when the file is shorter than 32
bytes, cannot be opened, or its header is not a version 2 one (`PSEQ`, byte 7
is 2).

**What is listed.** The names FPP's own list (`GET /api/sequence`) has: files
directly in the box's sequence folder whose name ends in `.fseq` (lower case,
as FPP's download route wants it) and does not start with a dot. Of those, the
regular files with a name that is fit to send. No filtering by playlist.

**What is not, and is counted in `cut`:**

- a name that cannot be sent: not valid UTF-8, a control character, a
  backslash, longer than 200 bytes, or holding `..`;
- a symbolic link, a folder or anything else that is not a regular file. FPP
  would serve a link's target; the plugin does not follow one, because it
  could lead off the box;
- the box's host-specific copies (`<name>-<host name>.fseq`,
  `<name>_<host name>.fseq`): their names hold the host name, and no payload
  carries one. The plain file beside one gets `alt`;
- names that did not fit: see "Bounds".

FPP's upload files are not `*.fseq` names and are neither listed nor counted:
`<name>.fseq.replace` and `<name>.fseq.patch.<offset>`.

**When it is sent.**

- At start: 3 s after the plugin starts, plus one sample interval (50 ms) per
  file. 40 files: 5 s (unit test).
- After a change: the plugin looks at the folder once a second (names, sizes,
  times; no file is opened). A change is a name that came or went, or a file
  whose size, modification time or identity (device and inode) differs. The
  list goes out once the folder has shown no change for 3 s and the header of
  every new or changed file has been read, one per sample interval. In the
  unit test a file that was written until 21.5 s was announced at 25.05 s,
  and one that appeared whole at 10.2 s at 14.05 s: 3 to 4 s after the last
  write, plus 50 ms per changed file.
- Again when the broker connection comes back, and every 5 minutes, with the
  same text: nothing in the message counts or tells the time, so two messages
  differ only when the folder does.
- An empty retained message on this topic means the same as on `config`: the
  plugin was switched off or the box was given a new id or topic prefix.
  Forget the list.

**A file that is still being written** is not announced while it grows: every
write moves its size or time, and that starts the 3 s again. The list that was
sent before stays as it was until then, so for a file being written over in
place it shows the old entry while the file itself is already partly new. The
plugin cannot tell a finished file from one whose writer has paused for more
than 3 s (a stalled upload, a slow card); then the half-written file is
announced, and announced again when it is done. Verify each download.

**While FPP has a new file set aside.** FPP's chunked upload writes a file it
cannot lock, because FPP has it open, to `<name>.fseq.replace`. The list goes
on describing `<name>.fseq`, the old file, which is also what FPP still plays
and what `GET /api/sequence/<name>` still serves. FPP swaps the new one in
when it next opens that sequence or closes it (`checkForReplacementFile` in
`Sequence.cpp`, FPP 10.4, read, not tried on a box). The plugin sees the swap
at its next look, as a file with another identity, and the new entry goes out
3 to 4 s later. Nothing in the message says that a replacement is waiting.

**What it costs the box.** All of it is on the plugin's low-priority thread,
none on FPP's output thread. Per second: one pass over the folder's names and
one `stat` per `*.fseq` name. Per new or changed file: 32 bytes read from its
start, once. No frame data, no lock taken, nothing written, no file from
anywhere but the box's own sequence folder. The cost on a real board has not
been measured.

**Bounds.** The message is never longer than 16,384 bytes. An entry is about
86 bytes plus the name, so about 150 files with names of 23 characters fit;
223 files with names of 10 characters fit in the unit test. The longest entry
there can be is 520 bytes (a name of 195 quotation marks and `.fseq`, every
number at its longest), and 31 of those fit.
Past that, the names that come last in byte order are left off and counted in
`cut`. More than 1,000 listable files: the first 1,000 by name are followed,
the rest only counted.

From a box that sends no `files` message (an older build, or a broker that
drops the topic) the same facts can be had one file at a time, from its
`/meta`.

## From the FSEQ file to the sums

For a receiver that reads the FSEQ file itself, to work out any breakdown of
the light (per prop, per section of a string, per pixel) for the same window
as `ma`. The four things it needs to know, then the render id.

### a. Position and file name

The plugin sees both, per frame, from FPP's memory.

- **Position.** When FPP's output thread has read a frame from the file it
  stores `frame index x step time` (`Sequence::m_seqMSElapsed`), then runs
  the plugin hooks on that frame's data. When it sends a frame again it
  leaves the value alone. So the value names the frame that is in the data,
  through skips and repeats. (The time the hook itself is given is the frame
  number divided by a single-precision frame rate and cut to whole
  milliseconds. It does not divide back to the frame number for every step
  time, so the plugin does not use it.)
- **Name.** `Sequence::GetSeqFilenameCopy()`, the file FPP has open.
- **On a MultiSync remote** both are the box's own: the box opens its own
  copy of the file the player names, starts it at the player's frame, and
  then keeps up by skipping frames of that copy or by running slightly
  faster or slower. The index is an index into the box's copy. It is the
  same index in every copy of one render: the copies have the same frames
  (checked on 2026-12-13 for three sequences on the player and on three
  boxes: same frame count, same step, same id).

Two things about the files, found while checking:

- **A box's copy is not the whole show.** The upload from xLights writes each
  box a sparse file with that box's channels only: on the show this was
  checked on, 7,050 channels from channel 126,113 on one box, 1,428 from
  99,297 on another, 48,588 from 0 on a third (offsets counting from 0). The
  player's own copy held 8 channels. The complete file is the one xLights
  writes on the PC it renders on, and that one can be sparse too.
- **The same name is not the same render.** A sequence rendered again after
  the upload has the same name, the same frame count and the same step, and
  another id than the copies on the boxes. See "The render id" below.

### b. From the channel data to a port's four sums

The channel data is what the hook is given: FPP's channel buffer, one byte
per channel. FPP puts a frame's bytes at the channels the file's header
names: a version 2 file lists ranges (first channel counting from 0, and
length), and a frame's data is those ranges one after another; a file
without ranges starts at channel 0.

The string config is the box's `co-bbbStrings.json`
(`GET /api/channel/output/co-bbbStrings` on the box).

1. Take each entry of `channelOutputs` that has an `outputs` list and is not
   `"enabled": 0`, in file order.
2. In it, each entry of `outputs` is a port: FPP's port number is
   `portNumber + 1`. Its strings are the entries of `virtualStrings`, in
   list order. The order does not change a port's sums (they are sums over
   all its strings), only which pixel is where along the wire.
3. Per string:

   | Key | Use |
   |---|---|
   | `startChannel` | Offset of the string's first data byte in the channel buffer, counting from 0. |
   | `pixelCount` | Pixels that get data. 0 or less: the string is skipped. |
   | `groupCount` | Pixels per node. 1 or less counts as 1. |
   | `colorOrder` | Only its length matters: 4 letters is 4 channels per node, 1 letter is 1, anything else 3. |
   | `brightness` | Percent. Outside 0 to 100 counts as 100. |
   | `gamma` | A number in a string. Limited to 0.01 to 50, rounded to four decimals. |
   | `nullNodes`, `endNulls` | Null pixels before and after. They use no channels and add nothing to the sums; they count in `nul`. |

   Nothing else in the string's entry changes the sums (`zigZag`, `reverse`,
   the description, the smart-receiver keys).
4. `nodes = ceil(pixelCount / groupCount)`. The string reads
   `nodes x channels per node` bytes from `startChannel`. A string that would
   run past the end of FPP's channel buffer (8,388,608 channels) is not
   counted.
5. The brightness table, as FPP computes it:
   `table[x] = round(min(255, (brightness x 2.55) x (x / 255) ^ gamma))`
   for x = 0 to 255, halves rounded away from zero, with every step in
   single-precision floating point (2.55, the product, the division, the
   power and the last product are all C `float`; in JavaScript, `Math.fround`
   around each step). Double precision is not the same table: at gamma 1.0
   it differs from FPP's in at least one entry for 63 of the 100 brightness
   settings (331 entries in all; brightness 35 is not one of them), and at gamma 0.8, 1.8, 2.2 and 2.5 for 2 or 3 settings
   each. With a gamma other than 1.0 the power function itself can round
   differently between libraries; `r`, `g`, `b`, `mx` in the message are the
   check.
6. Node `i` (from 0) is at `c = startChannel + i x channels per node`. With
   `x = table[data[c]]`, `y = table[data[c + 1]]`, `z = table[data[c + 2]]`
   and `w` pixels in the node (`groupCount`, or what is left of `pixelCount`
   for the last node):
   `r += w x`, `g += w y`, `b += w z`, `mx += w max(x, y, z)`.
   The fourth channel of a 4-channel node is not read. A 1-channel node has
   only `x`: `r += w x`, `mx += w x`, nothing to `g` and `b`.
7. A port's four sums for a frame are the totals over all its strings.
   `px` in `config` is the total of `pixelCount`, `nul` the total of the null
   pixels, both over the strings that are summed: a string with no pixels, or
   one that runs past FPP's channel range, adds to neither.
8. Per window, per port: the mean of each sum over the frames in the port's
   `sf` list, rounded to one decimal, halves away from zero.

**Colour order.** `r`, `g` and `b` are the first, second and third channel of
each node as they stand in the channel data, which is the order the file has
them in. `colorOrder` tells the driver in which order to put them on the
wire; it does not change which is which here.

**Which ports.** Only ports with pixels, known to FPP's output monitor, with
their own current sensor. Ports on smart receivers are not reported.

### c. What else changes the values

Between the file and the hook, in the order FPP applies them:

| What | Seen in the message |
|---|---|
| Channel data arriving over the network (bridge input) laid over the frame | `ov` has 4 |
| Another plugin changing the data as it is loaded | not seen |
| FPP effects | `ov` has 1 |
| Video played onto a pixel overlay model | not flagged as such; whether it shows as an overlay model was not checked |
| Pixel overlay models | `ov` has 2 |
| FPP's channel tester | `ov` has 8, `test` is 1 or 2, and `fseq` is left out |
| Another plugin changing the data just before output, if FPP runs it before this one | not seen |

After the hook: the output processors (`proc` in `config` counts them; the
sums are taken before they run), then the string driver's brightness and
gamma, which the plugin applies itself with the same table.

`ov` is per window: it is set if the thing was there for any frame of the
window that the plugin saw (it misses frames only in the windows that also
lose `fseq` for it). With `ov` = 0, `test` = 0 and `proc` = 0, and no other plugin on the
box that changes channel data, the sums are the file's frames through the
recipe above and nothing else.

### d. Which frames the samples were paired with

`fseq.sf`, per sensor group. With it the four sums can be worked out again
from the file exactly, apart from the one-decimal rounding: the unit tests do
that for a one-group and a two-group board and get the reported `r` to within
0.05.

### The render id

The 64-bit id in the FSEQ version 2 header (bytes 24 to 31, little endian)
identifies a render. xLights sets it when it renders, and the upload to the
boxes keeps it: the player's copy and three boxes' copies carried the same id
for each of three sequences (checked on 2026-12-13), although each copy holds
different channels.

`fseq.id` carries it. FPP keeps the id only inside its open-file object,
which a plugin cannot reach, so the plugin reads it from the file. Its rule
for that: it may read sequence files stored on its own box, and none from
anywhere else. What it does with that, and nothing more:

- **One file.** The box's own copy of the sequence FPP is playing, in the
  box's sequence folder, found the way FPP finds it: `<name>`, or on a remote
  the box's own `<name>-<host name>.fseq` or `<name>_<host name>.fseq` beside
  it when the box has one. In that case the id is that file's, `name` stays
  the plain name, and FPP's API serves the plain-named file, so the two ids
  differ: rightly, because the plain-named file is not the one on the wire.
- **32 bytes, read only.** The fixed header. No frame data, no other file.
- **Once per run.** When the first window that carries `fseq` closes, which
  is a second or two after a sequence starts, starts again or jumps back.
  Not per window, not per frame, and not on FPP's output thread.
- **Checked against what FPP plays.** The id is sent only from a version 2
  header (`PSEQ`, byte 7 is 2) whose frame count (bytes 14 to 17) and step
  time (byte 18) equal `nf` and `st`.

`id` is left out, for the whole run, when:

- the file cannot be opened, is not a regular file, or is shorter than 32
  bytes. A symbolic link is not followed (since the `files` build of
  2026-12-13): it could lead off the box;
- the header is not a version 2 one. (A version 1 file has no id in its
  header; FPP's `ID` for one is the file's modification time.);
- the header's frame count or step time is not what FPP is playing;
- the name is not a plain file name;
- the box is a remote playing `fallback.fseq` and also has a host-specific
  fallback file: the name cannot say which of the two FPP opened.

What it cannot rule out: the id is read from the file's path a second or two
after FPP opened it. A file put in that place in between, with the same frame
count and step time, would give its id while FPP plays the one it opened.
FPP's own chunked upload does not do that: while FPP has the file open it
sets the new one aside as `<name>.replace` and swaps it in when the sequence
is next opened or closed (`www/api/controllers/files.php` and `Sequence.cpp`
in FPP 10.4, read, not tried). The id can be `"0"`: a writer that left the
field empty.

Without `id` (an older build, or left out):

- `nf` and `st` are sent. They catch a different song under the same name,
  not a second render of the same song.
- The id of a box's copy can be read from the box:
  `GET /api/sequence/<name>/meta`, field `ID`, a decimal string.
- `r`, `g`, `b`, `mx` are the check: worked out from the right render they
  match the message, window after window.

### Getting a box's copy of a file

For a receiver that fetches each box's own copy while the show is idle. From
FPP 10.4's source and checks on one show on 2026-12-13; what was measured and
what was only read is marked.

- **`GET /api/sequence/<name>` sends the file's bytes** (read in
  `www/api/controllers/sequence.php`; no file was downloaded in the check).
  `Content-Type: application/octet-stream`, and no `Content-Length`: Apache
  drops it, so the reply is chunked and its length is not known in advance.
  `GET /api/files/sequences` lists each file with `sizeBytes` (read, not
  called).
- **The name.** `.fseq` is added when the name does not end in `.fseq` or
  `.eseq`, so both forms reach the same file (read). The route's name is
  URL-decoded: `/meta` was called with bare names and a space as `%20`
  ("Feels%20Like%20Joy") on the player and three boxes and answered
  (measured). `/meta` and the download share the same name handling (read).
- **What a box's copy is like.** Measured through `/meta` on three boxes, for
  three sequences: zstd (`CompressionType` 1), one sparse range, 25 ms. The
  check did not print the boxes' version field; the player's copy of the same
  upload is 2.2, written by xLights 2026.21. Block counts were not measured
  on a box. The writer in FPP 10.4's source gives, for 9,381 frames: 3 frames
  per block in 3,127 blocks for a box with 48,588 channels, 9 per block for
  one with 7,050, and 45 per block after a first block of 10 for one with
  1,428. That rule matched the one file that could be measured, the PC's full
  render (2.2, zstd, 3,130 block slots of which 3 are empty, 3 frames per
  block). Read the block table from the header (the count is 12 bits: the
  high nibble of byte 20 and byte 21; skip entries of length 0), do not
  assume it.
- **Sizes and time.** Not measured on a box. The PC's full render packs to
  15.5 % of its raw size; at that ratio the largest file of the 48,588-channel
  box would be about 70 MB and of the 1,428-channel box about 2 MB. A box's
  ratio will differ. How long a box
  takes to serve a file is not known.

## Rules for the judge

1. **Match `cfg`.** If a `ports` message carries a `cfg` you have no `config`
   for, wait for the `config`; fitted coefficients belong to a port, but `px`
   and `nul` belong to a `cfg`.
2. **Skip** a message with `test` = 2, and a port with `n` = 0 or without
   `r`, `g`, `b`. A port that has `r`, `g`, `b` but no `mx` comes from a
   plugin built before the field existed: it can be scored with a
   three-sum model, not with one that needs `mx`.
3. **`on` = 0 or `ok` = 0** is a state to report, not something to score
   against the model: see "Faults to report" below.
4. **`frames` = 0** means the output is idle. The sums then describe the last
   frame FPP sent, which may be long ago.
5. **Decide on several windows in a row.** Each sample is paired with the
   frame that was on the wire to within about one frame; a window that
   contains a large jump in brightness can be off by a small share of that
   jump.
6. **Fewer samples on two-group boards.** With `groups` = 2 each port is read
   about half the time, so expect `n` of roughly 10 per second against 20 on
   a one-group board, and odd and even ports are sampled at different instants.
   The pairing covers that: each port's sums are taken at its own sample
   instants.
7. **Freshness.** No message for a few windows means the box, its fppd or the
   broker link is down. There is no last-will message.
8. **`proc` above 0**: judge that box on idle current only (fuse, port off,
   no load). Do not learn from or score its `r`, `g`, `b`, `mx`.

## Faults to report

This assumes that every string is powered only from its own port, with no
power fed in from anywhere else. Then a port's current is its whole string's
current, and every port listed in `ports` should be drawing at least idle
current whenever it is on, lit or dark.

| Fault | What the messages show |
|---|---|
| **No load**: nothing plugged in, a broken feed wire, or a string that should be there and is not | `on` = 1, `ok` = 1 and `ma` near 0. Needs no model and no light on the string: `px` pixels draw about `idle × (px + nul)` even when dark. |
| **Port off** | `on` = 0 while `frames` is above 0. With `frames` = 0 the box is idle and FPP may have switched its ports off itself; that is normal. |
| **Fuse tripped** | `ok` = 0. |
| **Power but no data** (the water-in-the-splice case: 24 V present, eFuse fine, pixels not responding) | `on` = 1, `ok` = 1, `r`, `g`, `b` well above zero, and `ma` stuck near `idle × (px + nul)` or near whatever the string last latched. The model predicts far more than is measured, window after window. |
| **Part of a string out, or extra draw** | `ma` below or above the model by more than the fitted tolerance, several windows in a row. |

Notes:

- Zero current on a port that should have lights is always a failure to
  report. A port that has pixels configured in FPP but deliberately has
  nothing plugged in will therefore show as "no load" for good: take its
  pixels out of FPP's config, or keep a list of ports to ignore in the
  receiver.
- The current sensors read 0 below roughly 50 mA (FPP subtracts a fixed
  offset). Judge "no load" as a share of `idle × (px + nul)`, not as exactly
  zero.
- **A string that is already faulty when the receiver first sees it.** `r`,
  `g` and `b` are sums over the port's pixels, so `kR`, `kG` and `kB` are
  milliamps per unit of pixel value: they describe the pixel, not the port,
  and should come out about the same on every port with the same kind of
  pixel.
  - **Dead from the first window: can be found.** Take the median of the
    ports whose models are ready as the show's reference. A port with no
    model yet, or with one that is implausible beside the reference
    (full-white current per pixel under 10 % of it), is judged against the
    reference: "no load" under a quarter of the expected idle current,
    "power but no data" when the light should add at least 150 mA and the
    port shows under a quarter of that. (Those are the thresholds of the
    first receiver built against this document.) It needs other healthy
    ports on the show, not history of its own.
  - **Partly out from the first window: not found by that.** A string with,
    say, 40 % of its pixels dark fits a model at 60 % of the others' and is
    believed. Catching it needs a "well below the other ports" check, and
    how wide that must be depends on the spread between pixel makes and
    string lengths: it waits for real data, with a bench sweep as its best
    input.

## Bounds

The plugin stays inside the right-hand column. A receiver should accept at
least the middle one; the first receiver built against this document drops a
whole message that is outside it.

| Field | A receiver accepts | Plugin sends |
|---|---|---|
| message size | `ports` up to 16,384 bytes, `config` up to 8,192 | 80 to 90 bytes per port in `ports`, under 100 for a port of up to 1,000 pixels: 2.2 kB for 28 ports in the unit test, at most 6.5 kB for 64. `ov` adds 7 bytes. `fseq` adds about 70 bytes, the name, up to 28 for `id`, and 2 to 4 bytes per sample: about 200 bytes at the default settings, at most about 2.5 kB (a 10 s window sampled every 20 ms). `g` adds 6 bytes per port to `config`. |
| `v` | 1 | 1 |
| `p`, number of ports | 1 to 128, at most 128 ports | at most 32 on these capes. The plugin itself has no cap. |
| `px`, `nul` | 0 to 100,000 | whatever FPP's string config holds |
| `n`, `frames` | 0 to 100,000 | at most 500 and about 1,000 per window |
| `win` | 50 to 120,000 | the setting, 250 to 10,000, in `config`. In `ports`, as measured: never under half the setting, so 125 or more |
| `sample` | 0 to 120,000 | 20 to 1,000 |
| `groups` | 1 to 8 | 1 on a K8-Max, 2 on a K32-Max, never below 1 |
| `cfg` | eight lower-case hex digits | the same |
| `test` | 0, 1 or 2 | the same |
| `ma` | finite; below 0 is read as 0; above 1,000,000 fails | one decimal |
| `r`, `g`, `b` | all three or none, each 0 or more | all three or none |
| `mx` | optional: a receiver that does not know it ignores it | with `r`, `g`, `b` or not at all, 0 or more |
| `fpp`, `cape` | strings up to 200 characters | FPP's version and the cape's name: printable ASCII, at most 64 characters |
| `ov`, `fseq` (with `id`), `ports[].g` | optional: a receiver that does not know them ignores them | as described above; `ov` 0 to 15 |
| `files` (the message) | up to 16,384 bytes, the same cap as `ports` | at most 16,384 bytes; `name` 1 to 200 bytes; `id` 1 to 20 digits; `nf` 0 to 4,294,967,295; `st` 0 to 255; `bytes` and `mt` 0 or more; `alt` 1 or absent; `cut` 1 to 4,294,967,295 or absent |

Unknown keys are ignored, so a new field does not need a new `v`.

## Not in version 1

- The white channel of four-channel pixels is not summed, and is not a
  candidate for `mx`.
- Ports on smart receivers and ports without a current sensor are not listed.
- The plugin reports only. It never switches a port off.
- A term for anything that is not linear in the four sums. The bench sweep
  found all three pixel types a straight line in level (50 % draws half of
  what 100 % draws, above idle), so an earlier note here, about 47 % of full
  current at 36 % level, does not hold for them. If a later pixel type needs
  more than the four sums, that is version 2 and `v` changes.

## Size

A K32-Max with 28 reported ports sends about 2.2 kB per window, and about
0.2 kB more while a sequence plays (`fseq`).

`files` is about 110 bytes per file (a 23-character name), every 5 minutes
and when the folder changes: 3.2 kB for 40 files in the unit test.
