# Demo video plan (target 2:45, hard limit 3:00)

The guided demo on the dashboard (button **Guided demo**, key **D**, or open
`/?demo`) runs the whole fault sequence with captions in about 62 s. Record
it in one take against the **QNX target**, so the header chip reads
`QNX 8.0`. Everything else in the video is built around that take.

## Shot list

| Time | Picture | Voice-over (about 150 words a minute) |
|---|---|---|
| 0:00–0:15 | Title card: "Backstop: AI can fail. The robot shouldn't." over the dashboard with the robot balancing | "AI models are moving into robots and medical devices. They crash, they hang, they produce garbage, and they get updated in the field. What stops one bad answer from reaching the motor?" |
| 0:15–0:40 | Architecture diagram (README) building up: doer → guard → plant, with the 4 checks appearing one by one | "Backstop is a guard that sits between the AI and the actuator on QNX 8. A thousand times a second it asks four questions: is the AI alive, did it answer in time, is the answer valid, and does it keep the robot inside the region a simple, proven controller can always recover from? If any answer is no, the safe controller drives, in the same millisecond." |
| 0:40–1:42 | **Guided demo take** (62 s), full screen. Let the captions do the talking; voice only between steps. | Short lines matching the captions: "Crash: caught in the same cycle, restarted." "Hang: killed after 100 ms, never unsafe." "Garbage output: never reaches the motor." "A shove: the guard predicts the AI's next move is unsafe." "Now the interesting part: live model updates. A subtly broken model: on probation it must stay well inside the safe region. It doesn't, so it's rolled back. A corrupt file: refused. A tampered file with a perfect checksum: refused, it isn't signed by us. A model that's too slow: rolled back on its first late answer. A good model: promoted, and the robot never stopped." |
| 1:42–2:10 | Terminal in the QEMU window: `uname -a` → `pidin \| grep -E "backstopd\|doer\|plantd"` → `slay -s KILL doer` → `slay -s KILL backstopd` (the guard itself) → `cat /dev/backstop/events` showing `guard restarted: driver held robot … ms` → `on -T doer_t bs_attack` (0 of 5 allowed) | "This is all native QNX: a resource manager the AI talks to, timer pulses for the deadline, and the kernel telling us the instant a process dies. Here I kill the AI by hand. And the guard itself: the motor driver notices within 5 ms and holds the robot until the guard is back. And with a QNX security policy, even a hacked AI can't go around the guard: it can't reach the motor, can't issue commands, can't even read the guard's state." |
| 2:10–2:30 | The comparison table from `make compare` (README, *Backstop vs. no guard vs. a watchdog*): three columns of falls, Backstop's all zero | "Is the guard doing the work? Same faults, same moments, three systems. With no guard, a hung AI or a bad update drops the robot every time. A standard watchdog fixes hangs, but a bad model still drops it every time. With Backstop: zero falls. On QNX itself the AI answers in under 7 microseconds on average, against a 400 microsecond deadline." |
| 2:30–2:50 | Slide: other uses (surgical robots, infusion pumps, drones, AGVs), then repo URL + Apache-2.0 | "The AI doesn't need to be trusted, and it doesn't need to be certified. Only the guard does, and its decision logic is about 450 lines of plain C. Backstop is open source under Apache 2.0." |

## Recording checklist

- [ ] Target freshly started (`backstop-start.sh`) so counters start at zero.
- [ ] Browser at 1920×1080, zoom 100 %, dark theme, no other tabs or bookmarks bar.
- [ ] Open `http://localhost:8080/?demo` and start recording before the page loads.
      The demo starts 1.5 s after load.
- [ ] Header chip shows **QNX 8.0**, not "host simulation".
- [ ] Record the terminal segment separately; large font (18 pt or more).
- [ ] Captions on YouTube; title includes "QNX".
- [ ] Final length under 3:00 (check after export, not in the editor).

## Backup plan

If the QNX target misbehaves on recording day, record the guided demo from
`make web` (host simulation) and say so in the video. Keep the terminal
segment on QNX, since that's the proof-of-platform the rules ask for.
