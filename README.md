# YouTube NONG (Geometry Dash 2.2091, Geode 6.2.1, Windows)

## 1. Build the mod (free, on GitHub)
1. Make a GitHub account and a new repository.
2. Upload everything in this folder, including the `.github` folder.
3. Open the **Actions** tab and wait for "Build mod" to turn green.
4. Open that run, download **youtube-nong**, unzip it. Inside is a `.geode` file.
5. Put the `.geode` file in your Geometry Dash folder under `geode/mods`.

If the build turns red, copy the error text and send it to Claude.

## 2. Add the helper programs (once)
Open a level, press **NONG**, press **Tools folder**. Put these four files in it:
- `yt-dlp.exe` from https://github.com/yt-dlp/yt-dlp/releases
- `ffmpeg.exe` and `ffprobe.exe` from https://ffmpeg.org/download.html (pick a Windows build, they are in its `bin` folder)
- `deno.exe` from https://deno.com

## 3. Use it
The **NONG** button is on the level page, your own levels, the editor pause menu and the in-game pause menu.
Each level keeps its own song. After changing it from the pause menu, exit and re-enter the level.

- Paste a YouTube link, type a start time if you want (like `1:15`), press **Download**.
- **Set start** changes the start time without downloading again.
- **On / Off** switches between your song and the normal one.
- **Remove** deletes your song for that level.

## Good to know
- If the level's own song is not downloaded yet, download it with the game's button first.
- Levels you made but have not uploaded are remembered by name. Renaming one loses the link.
- The level's own song offset (in level settings) is still added on top of your start time.
- The play button on the song box still previews the normal song.
- Only download audio you are allowed to use. YouTube's rules limit downloading.
