# NetEase media helper

Build with `../Build.ps1` using VS 2022 and Windows SDK. No account cookies or application patching are required. `media.exe` emits one UTF-8 JSON object and exits 0 on success, 2 on a valid but unsuccessful operation, or 1 on an exception. The caller should enforce a 25-second process timeout.

## Commands

- `status`: `{ok,pid,title,artist,status,position,duration,has_cover}`. Only `cloudmusic.exe` sessions are selected; no fallback to another app.
- `status --cover`: also returns `cover_rgb565`, `cover_width`, `cover_height`. The image is 96 x 96, row-major RGB565 little endian, base64 encoded (18,432 decoded bytes). Cover failure is independent of basic status and reported as `cover_error`.
- `pause`, `resume`, `next`, `previous`: request the operation through Windows SMTC, return current status plus `accepted`. The caller must observe subsequent status to verify delayed client transitions. `ok` for these commands means Windows/client accepted the request, not necessarily audible playback.
- `search --query "ALL MY FELLAS" --artist "Frizk"`: anonymous HTTPS search, returns up to 20 candidates with song IDs. `--artist` is optional.
- `resolve --query "ALL MY FELLAS" --artist "Frizk"`: same strict matching as play; returns `{ok,selected:{id,title,artist,artists}}` without launching or playing.
- `play-id --id 2083395478 --title "ALL MY FELLAS" --artist "Frizk"`: play a previously resolved ID. Requires positive decimal ID, nonempty title and artist, max 128 characters and no control characters. Confirms actual matching title/artist and Playing status. Preserve the selected artist's ` / ` concatenation when passing multiple artists.
- `ensure`: launch the installed client if no NetEase SMTC session exists, wait up to 10 seconds for a session. Sends no play request. Existing client startup autoplay preferences are not changed.
- `play --query "ALL MY FELLAS" --artist "Frizk"`: search and require exactly one exact title/artist match (case, Unicode whitespace and punctuation insensitive; parenthesized version words remain significant). Zero or multiple matches return candidates without starting playback. Calls the installed client using the official website's `orpheus://BASE64_JSON` play command, then waits up to 7.5 seconds for matching title/artist and `Playing` in SMTC. Rights, account or network failures remain failures. Does not acquire audio URLs or bypass playback permissions.
- `--self-test`: eleven deterministic matching/encoding/input checks, no app action.

Start the desktop client and select a song for SMTC control. The helper uses the running client's path. To allow launching a closed client, set `AIOT_CLOUDMUSIC_EXE` to the absolute path of your installed cloudmusic.exe before starting the bridge.

## Verified on 2026-11-26

- Built with existing local compiler; self-test passed 11 checks after the final matching update.
- Read actual paused NetEase session (title and artist available).
- Public search returned song `2083395478`, ALL MY FELLAS / Frizk, alongside distinct alternate versions.
- Current cover decoded and resized successfully, 96 x 96 / 18,432 bytes.
- Native SMTC requires desktop-user access; sandbox denial is not an unsupported-player result.
- Playback mutations are tested by the main integration task, not by this component author.
- Current client reports zero position/duration. No lyrics/timeline assumption is made.

## Primary evidence

- Windows session control API: https://learn.microsoft.com/en-us/uwp/api/windows.media.control.globalsystemmediatransportcontrolssession
- NetEase official song page: https://music.163.com/song?id=2083395478
- Official page script (read during development): https://s3.music.126.net/web/s/pt_song_index_7b01779146ea6d788fc29e7595d82870.js
- Official core script: https://s3.music.126.net/web/s/core_bed3a891fcb580c670f4f4c1580f79b0.js

The official scripts use `orpheus://` followed by base64 of a JSON object containing `type`, `id`, and `cmd`. The public search endpoint was checked directly against NetEase over HTTPS. Neither is a promised stable public SDK; future client/API changes may require adaptation.

Chinese resolution regression: 夜空中最亮的星 / 逃跑计划 (25706282), 少年锦时 / 赵雷 (29567192), and punctuation-free 记得吗你还学过化学 / 李政老师 (439111045) resolved uniquely without playback.
