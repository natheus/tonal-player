# Changelog

## 0.7.1 (December 2026)

- **Search and popular tracks play again:** a change on Spotify's side made the audio engine refuse tracks played from
  search results and from an artist's popular tracks, with a misleading "Premium required" message. Tonal now ships
  librespot with a fix, and only mentions Premium when that is the actual reason.

## 0.7.0 (December 2026)

- **Picks up where you left off:** Tonal now opens with the last track paused where it was, and play continues the
  same playlist. Before, only the track survived a restart and the music stopped when it ended.
- **Play button in step with the music:** pausing and resuming quickly could leave Tonal showing "paused" while the
  music played, and then it would not recover from a dropped connection.
- **Sleep timer:** the moon button in the player bar pauses the music after 15, 30 or 60 minutes, or at the end of
  the track.
- **New version notice:** once a day Tonal checks GitHub for a new release and shows a download button. It never
  downloads or installs anything by itself.

## 0.6.0 (December 2026)

- **Playlist covers:** click the cover of one of your playlists (or use its ⋯ menu) to pick an image from your
  computer. Tonal crops it to a square and shrinks it to what Spotify accepts. The first time, Spotify asks you to
  authorize Tonal again, now with permission to upload images.
- **Drag tracks to playlists:** drag a track sideways from any list and drop it on one of your playlists in Your
  Library.

## 0.5.0 (December 2026)

- **Faster response:** clicking a track or pressing next changes the title, cover and progress bar right away
  instead of after Spotify's reply. Going back to a page you just visited is nearly instant and makes fewer
  requests, and the first playlist you open no longer freezes the window for a moment.
- **Spotify usage quota:** when your developer account runs out of requests, Tonal now says so and stops calling
  that feature until Spotify allows it again, instead of repeating the request. Creating a playlist from setlists
  stops with a message rather than producing an incomplete one.
- **Expired sign-in:** Spotify now expires an app's authorization 6 months after you sign in. The login screen
  explains it, and says so when the Client ID is the problem instead.
- **Other people's playlists:** Spotify lists their tracks again, and the notice for the ones it doesn't list no
  longer blames development mode.
- **Qt 6.12 LTS:** release packages move from Qt 6.8.3, which no longer gets open-source updates.

## 0.4.2 (November 2026)

- **Audio output:** Tonal now follows the Windows default output device. Switching to headphones or other
  speakers moves the sound there after a short pause, at the same point in the track; before, it kept playing on
  the previous device until Tonal was restarted.

## 0.4.1 (October 2026)

- **Taskbar buttons:** hovering over Tonal in the taskbar shows previous, play/pause and next buttons under the
  window thumbnail, like other music players.

## 0.4.0 (October 2026)

- **Lyric translations:** a **Translation** button in the lyrics view adds a subtitle under each line in the app
  language (Brazilian Portuguese or English). Lines already in that language get none, so Brazilian songs stay as
  they are. Translations come from Google Translate with no sign-up, or from DeepL with your own free API key, and
  are cached on disk; the ⋯ menu translates a song again (with either service) or deletes its translation or all
  saved ones.

## 0.3.0 (October 2026)

- **English interface:** Tonal is now available in English and Brazilian Portuguese. It follows the Windows
  language on first run, and you can switch it in the account menu (Tonal restarts to apply it). Dates and
  durations follow the chosen language too.
- **Setlists:** a new page (button next to Home) that searches a band's shows on setlist.fm and turns the checked
  shows into a private playlist. Shows stay checked when you search another band, so one playlist can mix bands,
  and songs repeated across shows go in once. It needs your own free setlist.fm API key, stored in Windows
  Credential Manager.

## 0.2.0 (October 2026)

- **Synced lyrics:** a microphone button in the player bar. The current line is highlighted, the lyrics follow
  the song and clicking a line seeks to it. Lyrics come from [LRCLIB](https://lrclib.net), and Tonal only sends
  it the track title while the lyrics view is open.
- **Playlists:** create one with the **+** in Your Library, rename it and edit its description (click the
  title), delete it, add tracks to a playlist and remove them from any track's menu, and drag tracks to reorder
  them. On your first edit, Tonal asks you to authorize it again in Spotify, now with access to your private
  playlists.
- **Media keys and the Windows media flyout:** play, pause, next and previous from the keyboard, even with Tonal
  minimized, and the current track with its cover in the Windows media flyout.
- **Better protected login:** the Spotify tokens move from the registry to Windows Credential Manager. This
  happens automatically the first time the new version opens.

If you pinned Tonal to the taskbar, pin it again after updating: the old pin may open as a separate button.

## 0.1.0 (October 2026)

First release: home screen, search, Your Library, playlist, album, Liked Songs and artist pages, a player with
queue, Now Playing and device switching, and an audio engine (librespot) that recovers by itself when the
connection drops.
