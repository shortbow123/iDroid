# iDroid fixes and missing features

This list tracks what still needs fixing in iDroid and what it can't do yet, from tiann/iDroid's 236 open issues, its open pull requests and its .md files, checked against your fork (shortbow123/iDroid main as of 2026-12-11). Upstream merged about 50 changes on 2026-12-12 that your fork doesn't have yet; the "In your fork" column says so where it matters.

Statuses were updated on 2026-12-13. Main now includes upstream through #903, so the "In your fork" column shows where things stood on 2026-12-11. "PR #N" means a pull request on shortbow123/iDroid; other numbers are on tiann/iDroid.

## Camera

Still photos already work in both repos: the iOS Camera app takes front and rear pictures through Android's Camera2 ([guest/camera/README.md](https://github.com/tiann/iDroid/blob/main/guest/camera/README.md), upstream #231). Everything below is what's still broken or missing around it.

| Item | Source | In your fork (Dec 11) | Status (Dec 13) |
| --- | --- | --- | --- |
| Video recording does nothing: the camera offers no video formats and cameracaptured is refused the audio endpoint | #481 | No | PR #3 open |
| Microphone input to iOS, which video audio and Voice Memos need | #481, open upstream PR #609 | No | PR #2 open |
| A photo just taken shows black when opened, though its thumbnail draws | #442, #539, #555 | Partly: has an early 4:2:0 photo-plane fix; upstream's final fix (#556) landed 2026-12-12; needs testing | Done on main (45a3a39) |
| cameracaptured loads the GPU at boot even when Camera is never opened, freezing the UI on weaker GPUs | #370, #554, #619 | Partly: has the refused-pipeline cache (#510); lacks upstream's deferred pipeline creation (#600) and camera memory trim (#601) | PR #4 open; upstream #510, #600, #601 on main (86ed25a, 78d374c, 23bca69) |
| Camera adds about 480 MB of GPU memory on 8 GB phones; asks for a low-RAM toggle that turns camera GPU off | #586 | No | PR #1 open |
| Camera preview for third-party apps, not only the stock Camera | upstream #591 (merged 2026-12-12) | No | Done on main (5a278f8) |
| Barcode scanner and the Camera Control widget crash | #809, #662, #782 | No | Needs phone log (same crash as the widgets) |
| Camera pipelines refused on Mali (Pixel 8a) | #703 | No | Needs phone log |
| Camera doesn't work at all on phones that render on the CPU | #575, #169 | No | Blocked: needs a GPU, no code fix |
| Ultra wide lens from the back camera's widest zoom | open upstream PR #722 | No | PR #5 open |
| Flashlight through the camera's LED | #358, upstream #167 (merged 2026-12-12) | No | Done on main (f1aba576f) |

## Fixes needed

Most open issues are one-line "won't start" reports without detail; these are the problems that recur across several reports or that the maintainers' own files name.

| Item | Source | In your fork (Dec 11) | Status (Dec 13) |
| --- | --- | --- | --- |
| Home Screen and Control widgets crash ("Can't create CHSIntentReference"), sometimes taking the Home Screen down | #342, #597, #703, #782 | No | Needs phone log |
| Some apps have no internet because the system's name lookup (getaddrinfo) fails | #210, KNOWN-ISSUES.md | Partly: has an earlier version of the fix; upstream's final fix (#701) landed 2026-12-12 | Done on main (309a09d) |
| App Store can't connect because firmware prep turns off its background services | #804, #337, #428 | No | PR #6 open |
| Home Screen wallpaper stays black | #691, #703, #400, #599 | No | Done on main, except Pixel 8a (still open) |
| Safari pages crash, go white or fail on embedded content such as YouTube | #738, #530, #377, #760, #792 | No | Done on main (ab29967 and others) |
| Telegram and similar apps crash at launch | #682, #697, #704, #777 | No | Needs phone log |
| UI runs at 10 to 30 fps while waiting on GPU completions, making typing laggy | #671, #522, #554 | Partly: has the compile-thread fix (#554) and the wait measurement (#522) | PR #7 open (partial fix) |
| Mali GPUs without logicOp, dualSrcBlend or null descriptors fall back to the CPU | #28, #541, KNOWN-ISSUES.md | No: upstream fixed these 2026-12-12 (#541, #770) | Done on main (f6b8f10, 965e64a) |
| Samsung Exynos (Xclipse) GPUs freeze or aren't supported | #683, #464, #554, open upstream PR #686 | No | Done on main (e8610d0, 78d374c); upstream PR #686 left out |
| Some Adreno models fail the GPU check (Snapdragon 7 Gen 4, Adreno 710, 644, 613) | #61, #221, #814, #533, #782 | No | Adreno 644, 613: needs phone log. Adreno 710, 722: blocked on Turnip support in Mesa |
| Android's navigation gestures block iOS's swipe up and swipe down | #87, KNOWN-ISSUES.md | Partly: both have the Back-from-right workaround for Home | PR #8 open |
| Switching apps in multitasking restarts iOS | #472, #348 | No | PR #16 open (Mali-G615; keep over PR #19) |
| No sound at all on Snapdragon 8 Elite phones | #327, #527 | No | Done on main (8878b0a) |
| Notifications and Live Activities never appear | #740, upstream #623 (merged 2026-12-12) | No | Live Activities done on main (2603c5e); app notifications need phone log |
| Videos don't play | #717 | Partly: has the 4:2:0 '420v' plane support; needs testing | PR #9 open |
| Maps widget draws black | #716, open upstream PR #709 | No | Done on main (58ff9e2) |
| IPA installs fail or the app won't launch | #540, #156, #786, #519, upstream #543 (merged 2026-12-12) | No | PR #10 open; upstream #543 on main (59e22c1) |
| Keyboard crashes the app it opens in | #673 | No | Needs phone log |
| Long-running system aborts with a semaphore failure | #708, upstream #466 (merged 2026-12-12) | No | PR #11 open (may not be the full cause); upstream #466 on main (73fa808) |
| 8 GB phones swap heavily and Android kills iOS | #586, upstream #508 (merged 2026-12-12) | No | Done on main (fe1fea6); PR #12 open for zram swap |
| Power Off hangs on the spinner | #264, open upstream PR #648 | Yes | Done |
| A deleted preinstalled app comes back after reboot | #403 | No | PR #14 open (needs phone test) |
| Foldables show half a screen after folding and unfolding | #751 | No | PR #13 open |
| App icons lose their pictures after iDroid is force-stopped | #762 | No | Needs phone log |
| Shortcuts won't run or draw wrong | #734, #733 | No | PR #15 open |
| Haptics fire before the ringtone sounds | #741 | No | PR #17 open |

## Missing features

iOS still can't use several parts of the phone. The README and KNOWN-ISSUES.md say iOS has no cellular modem, so mobile data and calls (#358, #630) need a bridge to Android rather than a fix.

| Item | Source | In your fork (Dec 11) | Status (Dec 13) |
| --- | --- | --- | --- |
| iOS shows Wi-Fi off and no cellular service, though Android's connection works | KNOWN-ISSUES.md, #789, open upstream PR #235 | No | PR #21 open (Wi-Fi only; cellular blocked: no modem) |
| Location (GPS) from Android | open upstream PR #459 | No | PR #18 open |
| Clipboard copy between Android and iOS | open upstream PR #536 | No | Done on main (4f41998) |
| Phone volume keys reach iOS while iDroid is in the background | open upstream PR #371 | No | PR #20 open |
| Native or custom display resolution | open upstream PR #284 | No | PR #23 open |
| Back up and restore iOS systems | open upstream PR #608 | No | PR #22 open |
| Delete the .ipa after installing, or clean up storage | #677 | No | PR #26 open |
| Performance overlay in Settings | open upstream PR #788 | No | PR #24 open |
| Turnip GPU mode switch in Settings | open upstream PR #832 | No | Done on main (7d737c1) |
| Upstream features merged 2026-12-12: iPad mode, picture-in-picture, brightness control, install IPA from Settings with progress, boot milestones | upstream #404, #631, #532, #558, #761, #636 | No | Done on main (b9aee5a, bae6ba0, 7beb348, a41ef4e, e0acc60, 5e24e61); PR #25 open for iPad wallpaper and Restart |

App Store downloads stay out of reach: the README says they're encrypted and won't run. Older cores without LSE atomics (Cortex-A73/A53) are marked as never supported (#17).

## Sources

Issue and PR numbers in the Source column are on tiann/iDroid. The fork comparison matched commit titles on both main branches, so a change merged under a different title may be missed.

- [tiann/iDroid issues](https://github.com/tiann/iDroid/issues) (236 open, 177 closed, read 2026-12-12)
- [tiann/iDroid pull requests](https://github.com/tiann/iDroid/pulls)
- [README.md](https://github.com/tiann/iDroid/blob/main/README.md)
- [KNOWN-ISSUES.md](https://github.com/tiann/iDroid/blob/main/KNOWN-ISSUES.md)
- [gpu/README.md](https://github.com/tiann/iDroid/blob/main/gpu/README.md) ("What does not work yet")
- [guest/camera/README.md](https://github.com/tiann/iDroid/blob/main/guest/camera/README.md)
- [shortbow123/iDroid](https://github.com/shortbow123/iDroid) main and its .md files
