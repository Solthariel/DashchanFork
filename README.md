# DashchanFork

Android client for imageboards.

[![Последний релиз](https://img.shields.io/github/v/release/Solthariel/DashchanFork?label=%D1%80%D0%B5%D0%BB%D0%B8%D0%B7)](https://github.com/Solthariel/DashchanFork/releases/latest)
[![Загрузки релиза](https://img.shields.io/badge/dynamic/regex?url=https%3A%2F%2Fimg.shields.io%2Fgithub%2Fdownloads%2FSolthariel%2FDashchanFork%2Flatest%2FDashchanFork-release.apk.json&search=%22message%22%3A%22%28%5B0-9%5D%5B%5E%20%22%5D%2A%29&replace=%241&label=%D0%B7%D0%B0%D0%B3%D1%80%D1%83%D0%B7%D0%BA%D0%B8%20%D1%80%D0%B5%D0%BB%D0%B8%D0%B7%D0%B0&color=yellowgreen)](https://github.com/Solthariel/DashchanFork/releases/latest)
![Android 4.1+](https://img.shields.io/badge/Android-4.1%2B-3ddc84?logo=android&logoColor=white)
[![GPL-3.0](https://img.shields.io/badge/%D0%BB%D0%B8%D1%86%D0%B5%D0%BD%D0%B7%D0%B8%D1%8F-GPL--3.0-blue)](COPYING)

Fork of [DashchanFork](https://github.com/TrixiEther/DashchanFork) by [TrixiEther](https://github.com/TrixiEther),
which itself is a fork of [Dashchan](https://github.com/Mishiranu/Dashchan) by [Mishiranu](https://github.com/Mishiranu).
This fork reworks the video player and builds FFmpeg and the 2ch, 4chan and Endchan forums into the APK,
so the client works right after installation without the Dashchan Webm library and without extensions for these forums.

## Features

* Supports multiple forums using extensions
* Threads watcher and reply notifications
* Automatic filter using regular expressions
* Image gallery and video player
* Archiving in HTML format
* Configurable themes
* Fullscreen layout

## Screenshots

<p>
<img src="metadata/en-US/images/phoneScreenshots/1.png" width="20%" />
<img src="metadata/en-US/images/phoneScreenshots/2.png" width="20%" />
<img src="metadata/en-US/images/phoneScreenshots/3.png" width="20%" />
<img src="metadata/en-US/images/phoneScreenshots/4.png" width="20%" />
<img src="metadata/en-US/images/phoneScreenshots/5.png" width="20%" />
<img src="metadata/en-US/images/phoneScreenshots/6.png" width="20%" />
<img src="metadata/en-US/images/phoneScreenshots/7.png" width="20%" />
<img src="metadata/en-US/images/phoneScreenshots/8.png" width="20%" />
</p>

## Changes in 3.1.4-experimental-1.8

* Endchan: Overboard and Overboard (SFW) in the list of boards, their threads open on their own boards
* Endchan forum is built into the client, a separate extension is not needed for it anymore
* Endchan: correct number of replies and files in threads (it was always "5 replies"), correct time of posts made from 12:00 to 12:59, fixed links in original posts, sending of attachments and IP block bypass errors
* Fixed corrupted video after seeking when the server returns a part from another position
* Links to beta.2ch.hk are opened in the client
* Releases are published automatically by a tag, unit tests run in the build

Details are in [CHANGES-endchan.md](CHANGES-endchan.md) (in Russian).

## Changes in 3.1.4-experimental-1.7

* 2ch and 4chan forums are built into the client, separate extensions are not needed for them anymore
* 2ch: 2ch.org is the default domain, 2ch.su and 2ch.life are available in the forum settings, emoji captcha is the only captcha type left
* Video download is continued from the reached position when the connection is reset
* The built-in video player is enabled by default: FFmpeg 8.1 and dav1d 1.5 are built into the APK, the Webm extension is not needed
* Heavy videos (4K, 60 and 120 frames per second) are shown faster: late frames are skipped and don't slow down the sound
* Fixed colors of HD video
* Hardware decoding of H.264, HEVC, VP9 and AV1 with automatic fallback to software decoding
* Support for AVI, HEVC, AV1, MPEG-4 Part 2 (Xvid, DivX), MPEG-2, AC-3, E-AC-3, FLAC and other formats
* Fixed seeking, audio and video sync, and duration of truncated WebM files
* The changelog is built into the application and shows full version names, check for updates finds releases of this fork
* Fixed crashes in the video player, in the media viewer menu and on the changelog screen
* Removed unused code: old captcha types of 2ch, Subversion client, unused methods, strings and images
* The built-in video player requires Android 5.0 or newer

Details are in [CHANGES-video-fixes.md](CHANGES-video-fixes.md) (in Russian).

## Changes in DashchanFork:

* Added support for voting like on some boards, for example 2ch.org/news/ (only works with updated extension)
* Added the ability to hide threads with a swipe (activated in the settings)
* Fix app freezes while downloading when download folder contains many files
* Reworked ClickableToast, may fix display on some Android systems
* Google Search now uses Google Lens
* Added the ability to activate multi-threaded playback for videos (may improve performance)
* Captcha timer support with automatic reload for imageboards where this is supported
* Hiding the list of favorite threads
* Some interface improvements, with the ability to border highlight your posts and see your posts and replies on the scrollbar
* Additional functionality when attaching pictures (remembering settings, renaming a file)

### Screenshots of DashchanFork changes

<p>
<img src="metadata/en-US/images/phoneScreenshots/9.png" width="20%" />
<img src="metadata/en-US/images/phoneScreenshots/10.png" width="20%" />
<img src="metadata/en-US/images/phoneScreenshots/11.png" width="20%" />
<img src="metadata/en-US/images/phoneScreenshots/12.png" width="20%" />
<img src="metadata/en-US/images/phoneScreenshots/13.png" width="20%" />
</p>

## Building Guide

1. Install JDK 11 (Gradle 6.0.1 runs on JDK 8 to 13, newer Java fails with
   `Could not initialize class org.codehaus.groovy.runtime.InvokerHelper`)
2. Install Android SDK, define `ANDROID_HOME` environment variable or set `sdk.dir` in `local.properties`
3. Run `./gradlew assembleRelease`

The resulting APK file will appear in `build/outputs/apk` directory.

Video player libraries (FFmpeg 8.1 with dav1d 1.5) are built with `scripts/build-ffmpeg.sh` (Linux, Android NDK r23
or newer, CI uses r26d, meson and ninja) into `native-libs/ffmpeg` before `assembleRelease`. The app itself is built
with NDK 21.4. Without bundled libraries the player falls back to the Webm extension.

### Build Signed Binary

You can create `keystore.properties` in the source code directory with the following properties:

```properties
store.file=%PATH_TO_KEYSTORE_FILE%
store.password=%KEYSTORE_PASSWORD%
key.alias=%KEY_ALIAS%
key.password=%KEY_PASSWORD%
```

GitHub Actions signs release builds with the keystore from repository secrets: `KEYSTORE_BASE64`
(the keystore file encoded in base64), `KEYSTORE_PASSWORD`, and optionally `KEY_ALIAS` and `KEY_PASSWORD`.
Without these secrets the APK is signed with the public test key `signing/test-release.jks`.

### Building Extensions

The source code of extensions is available in
[Dashchan Extensions](https://github.com/Mishiranu/Dashchan-Extensions) repository(original from Mishiranu).
[Dashchan Extensions](https://github.com/Mishiranu/Dashchan-Extensions) repository(specifically for the fork with new modules and included updates).

The source code of the video player libraries extension is available in
[Dashchan Webm](https://github.com/Mishiranu/Dashchan-Webm) repository.

## Updates and changelog

The changelog is bundled into the APK: `metadata/versions.json` and `metadata/*/changelogs/*.txt` are copied
to assets during the build, so the list of changes works offline.

The client looks for its own updates in `update.json` attached to the latest release of this repository
(`URI_UPDATES` in `build.gradle`). The file is created by `scripts/make-update-data.py` during the CI build
and has to be uploaded to every release next to the APK. A new version is offered only when it is signed
with the same key as the installed one. The list of extensions (forums) is still read from
[Dashchan Meta](https://github.com/TrixiEther/Dashchan-Meta) (`URI_EXTENSIONS`).

## Built-in forums

Sources of the 2ch (dvach), 4chan (fourchan) and Endchan (endchan) extensions are compiled into the client, see
[extensions/README.md](extensions/README.md). Other forums are installed as extension packages as before.
A separately installed extension for a built-in forum is ignored.

## Releasing

`push-update.bat` (Windows, needs only [Git](https://git-scm.com/download/win)) commits all changes, pushes them
and pushes the tag named as `versionName` from `build.gradle`. The tag builds the APK on GitHub Actions and publishes
the release with notes from `metadata/ru/changelogs/<versionCode>.txt` (`scripts/make-release-notes.py`).
Running it again for the same version moves the tag and updates that release.

## Credits

* [Mishiranu](https://github.com/Mishiranu), author of [Dashchan](https://github.com/Mishiranu/Dashchan)
* [TrixiEther](https://github.com/TrixiEther), author of [DashchanFork](https://github.com/TrixiEther/DashchanFork), the base of this fork
* [DeliriumCuriosity](https://github.com/DeliriumCuriosity), HE-AACv2 playback fix in DashchanFork 1.6.6
* [All DashchanFork contributors](https://github.com/TrixiEther/DashchanFork/graphs/contributors)
* Authors of [Dashchan Extensions](https://github.com/TrixiEther/Dashchan-Extensions), the source of the built-in forums
* [Solthariel](https://github.com/Solthariel), video player rework, bundled FFmpeg and built-in forums in 1.7, Endchan in 1.8

## License

Dashchan is available under the [GNU General Public License, version 3 or later](COPYING).
