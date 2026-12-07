# To do

Things agreed but not started.

## Next — in this order

Agreed on 15 Nov 2026 for the next session. Details for each are further down.

1. ~~Commit the work from 15 Nov.~~ Done 16 Nov (PR #4).
2. ~~Fix the gap when the sample list is rebuilt.~~ Done 16 Nov: the table
   is built to one side and swapped in, rescanned once per list, and
   `trim.txt` is read only at boot. Host test: `test_manifest.cpp`.
3. ~~Back up the samples folder.~~ Done 16 Nov: BACKUP asks whether to
   include the WAVs; `samples.txt` and `trim.txt` always go in. Restore
   streams files of any size, puts them back in `/samples/`, then the server
   re-reads the list and settings (numbers kept) and empties its sample
   cache. A backup folder now lists up to 256 files for restore (was 33).
4. **Soak test** — play a whole set on the new server build while logging.
5. ~~ADD SAMPLE.~~ Done 17 Nov: ADD on the samples screen arms the server,
   which shows PRESS AND HOLD TO RECORD with a live mic level; hold its glass
   to record (30 s limit), let go and it plays straight back with KEEP /
   CANCEL / RESAMPLE (hold) on the server (a bezel tap cancels). KEEP hands
   it to the client, which names it on the keyboard
   (default `recNN`) and saves it into `/samples`, then opens the sample
   editor on it. Refused while a song plays or the organ is open.

Also done 16 Nov: per-sample transpose (±ST buttons) and velocity switch
(VEL ON/OFF) in the sample editor; the REED organ PROC sound, with its
CHAMBER resonance fitted to an oboe recording.

---

## 4. Soak test before a gig

Several changes on 15 Nov alter what the server does while a song plays:
samples loading in the background, the SD card at 25 MHz, the organ
switching in over a running song, keys playing a sample over a song. Each
passed its own check; none has run through a whole set.

Play a full set with the server on USB while the log is captured, watching:

- internal RAM — the lowest it gets (it was 59 KB after one song; the RAM
  print used on 15 Nov is temporary and has to be put back in for this);
- any SD read errors or failed loads at the faster card speed;
- samples arriving in memory, and anything that fails to;
- backup and restore, which read the tables that moved to PSRAM and have not
  been run since.

---

## SQ-80 in stereo (FM-1)

Agreed 6 Dec 2026, to do after FM-1_1025 has been tried and the CPU headroom
is known. The SQ-80 engine sums each voice to mono, (L+R)/2 in
`sq80_voice_render`, because an FM-1 track is mono. Measured over all 168
factory programs: 88 mono, 14 slightly stereo, 48 clearly stereo, 18 wide.

- Pan following the key (JAP-KOTO, HARPSICHORD, FIDDL2, OOOZE, MTLBEL,
  STEEL-MARIMBA, PWM DELAY) is lost completely in mono.
- Auto-pan (CHORUS-WURLY, PHASERPAD, DREAMY-DELAY, NATIVE-DANCE) becomes a
  tremolo.
- Off-centre voices (PROPHET, LEAD-DELAY1/2, BIG-GATE) only lose their place.

Plan: in SQ8L a voice's left and right are the same signal at two gains
(the amp's volL / volR). So the engine renders a centre signal as now, plus
a side signal S = x·(volL − volR)/2 into a second buffer. The FM-1 mixer
(fx.c `mix_block`) adds S to the left and subtracts it from the right for
that track, after the track's pan. That costs one extra per-track buffer and
a little CPU. Decide whether S goes through the track's DIST and sends, and
check the level against the mono sum.

