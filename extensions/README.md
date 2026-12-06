# Built-in forums

Sources of the forums from this directory are compiled into the client, so it works with these forums
right after installation, without separate extension packages.

| Directory | Forum | Version of the extension |
| --- | --- | --- |
| `dvach` | 2ch.org | 1.43-experimental-1.6 |
| `fourchan` | 4chan.org | 1.27-experimental-1.4 |
| `endchan` | endchan.net | 1.7-experimental-1.1 |

The sources are taken from [Dashchan Extensions](https://github.com/TrixiEther/Dashchan-Extensions)
(fork by TrixiEther of [Dashchan Extensions](https://github.com/Mishiranu/Dashchan-Extensions) by Mishiranu),
commit `0435d2b4840890525a39204c40c902580dc62d72`, directories `extensions/dvach` and `extensions/fourchan`
(`src` and `res` only). `endchan` is taken from the master branch of the same repository (version 1.7-experimental-1.0).

## Changes relative to the upstream sources

* `dvach`, `DvachChanLocator`: the offered domains are 2ch.org (default), 2ch.su and 2ch.life. The retired domains 2ch.hk,
  2ch.pm and beta.2ch.hk are convertable: links to them are opened and converted to the chosen domain.
* `dvach`, `DvachChanConfiguration` and `DvachChanPerformer`: emoji captcha is the only captcha type. The code of
  the text captcha and reCAPTCHA is removed together with the "full keyboard for captcha" option.
* `fourchan`, `FourchanBoardsParser` and `FourchanRulesParser`: `chan.library.TemplateParser` is imported
  instead of `chan.text.TemplateParser`.

* `endchan`, `EndchanParsing` (new class, covered by `test/com/mishiranu/dashchan/chan/endchan`):
  * the number of posts is read from `omittedPosts`/`omittedFiles` of current LynxChan (only the old typo
    `ommitedPosts` was read, every thread showed "5 replies"), the catalog uses `postCount`;
  * `creation` is parsed with `HH` instead of `hh` (posts from 12:00 to 12:59 UTC were 12 hours older)
    and with a date format per thread;
  * links of the original post got the thread number "null", links to other boards were rewritten
    to the current thread;
  * a flag file name without an extension crashed the page.
* `endchan`, `EndchanChanPerformer`: the threads array of a page is checked instead of the whole object,
  attachments are read completely (one `read()` could leave the rest of the file as zeros), a failed IP block
  bypass shows its error instead of "invalid response" and is attempted only once per post.

Everything else is byte for byte the same as upstream.

## Directory `support`

* `com/mishiranu/dashchan/chan/*/R.java`: resources of the forums are merged into the resources of the client,
  these classes map the identifiers used by the forums to the ones of the client.
* `chan/library/TemplateParser.java`: copy of `chan.text.TemplateParser` from
  [Dashchan Library](https://github.com/TrixiEther/Dashchan-Library), commit
  `5c24a345a05eba1610415664e25c01e9871c66ba`, with another package. Packages of extensions carry this class
  themselves, and the client has an old incompatible class with the same name for old extensions.

## How it works

* `build.gradle` adds `extensions/<name>/src` and `extensions/support/src` to the Java sources and
  `extensions/<name>/res` to the resources (`builtInExtensions`). jsoup is a dependency of `dvach`.
* `ChanManager.BUILT_IN_CHANS` registers the forums before installed packages are scanned. A separately
  installed extension with the same name is ignored.
* A built-in forum uses the class loader and the localized resources of the client. It has no package:
  "Uninstall extension" is hidden for it and it's listed as installed on the updates screen.
* `AndroidManifest.xml` declares the hosts of the forums, so links from other applications are opened
  by the client like extensions do.

## Adding or updating a forum

1. Copy `src` and `res` of the extension to `extensions/<name>`.
2. Add the name to `builtInExtensions` in `build.gradle` and to `BUILT_IN_CHANS` in `ChanManager`.
3. Add `R.java` to `support` with the resources used by the forum, check that resource names don't clash
   with the ones of the client.
4. Add the hosts to the intent filter in `AndroidManifest.xml`.
5. Run `./gradlew testReleaseUnitTest`: `BuiltInForumsTest` checks the steps 2-4.
