# Where the clips come from

Each clip is a cut of a Freesound recording, converted to 16 kHz mono by `host/sound_prep.py` (70 Hz high-pass,
8 ms fade in, 30 ms fade out) and given its 450 Hz speaker high-pass, because the stick's 1 W speaker plays almost
nothing below that. Carlos picked them (VoiceStick ADR-023). Each was matched to its source by normalised
cross-correlation against the 169 sounds `sound_prep.py` cut (correlation 1.000 for all); `start`-`end` is the
position in the original file.

**The licence of each recording is not checked yet.** Freesound sounds are CC0, CC-BY or CC-BY-NC, and the fork is
public (ADR-014): check each page (`https://freesound.org/s/<id>/`) before this branch is pushed, and add the
credit the licence asks for.

| Clip | Event | Freesound id | Author | Original file | start-end (s) |
|---|---|---|---|---|---|
| `listening.wav` | `dictation_started` | 172006 | missozzy | `young-female-cat-in-heat` | 65.40-65.67 |
| `recorded.wav` | `dictation_finished` | 538527 | escobarrb26 | `little-cat-meow` | 0.10-0.54 |
| `recording_failed.wav` | `dictation_failed` | 172006 | missozzy | `young-female-cat-in-heat` | 12.81-13.39 |
| `transfer_starts.wav` | `sync_started` | 732877 | jackhammer87 | `squeaky-cat-purring` | 8.44-9.91 |
| `chirp.wav` | `sync_complete`, `link` | 172006 | missozzy | `young-female-cat-in-heat` | 9.77-10.52 |
| `transfer_aborted.wav` | `sync_failed` | 172006 | missozzy | `young-female-cat-in-heat` | 30.89-31.41 |
| `wake.wav` | `wake` | 172006 | missozzy | `young-female-cat-in-heat` | 31.73-32.15 |
| `refusal.wav` | `refusal` | 448019 | lupsi | `cat-being-picked-up` | 0.00-0.47 |
| `double_purr.wav` | `setting` | 172006 | missozzy | `young-female-cat-in-heat` | 50.71-51.10 |
| `call.wav` | `call` | 177615 | aminut | `01-cat-miauing` | 0.33-0.86 |
| `transfer_runs.wav` | `transfer_runs` (loops) | 181957 | magnus589 | `fia-cat-purring` | 15.55-17.04 |

Not embedded: `purr.wav` (172006, 43.60-44.16 s), picked for cycling options; no firmware event uses it yet.
