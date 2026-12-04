# Sharing files with the guest Mac: "Send to Mac"

The guest Mac has no AirDrop — iOS exposes no AWDL or raw 802.11 to an app, so a guest behind
Henge can never appear in an iPhone or iPad's AirDrop sheet (see `docs/bluetooth-airdrop.md`).
This is the substitute: share a file from any app on the iPad and it lands in the guest's
shared folder, with a notification when it arrives.

## The flow

1. In any app, share a file, photo, video, PDF, or plain text and pick **Send to Mac**.
   The extension (`ios/Henge/SendToMac/`, target `SendToMac` in `ios/project.yml`) writes it
   into the App Group container `group.com.henge.app.shared`, under `Shared/`.
   - Files are copied as-is, with their original name. Images shared without a file fall back
     to PNG; plain text becomes a `.txt` named after its first line.
   - A name that already exists gets a number appended ("Photo 2.png") — never an overwrite.
   - The write goes to a `.part` name first and is renamed when done, so the app never stages
     a half-written file into the guest's folder.
2. The Henge app stages the group container into `Documents/Shared` — the folder `host/share.c`
   serves to the guest. This happens in `Sharing.prepare()` before a Mac starts, and every
   5 seconds while a session runs (`Sharing.stageSharedFilesPeriodically()`), so a file shared
   while the Mac is up in Split View or Stage Manager lands without a restart.
   `Documents/Shared` itself is never moved, so it stays visible in the Files app.
3. The guest sees the file at `~/Henge` (mounted by `tools/henge-agent.m`).
4. The agent watches `~/Henge` and posts a notification when a new file appears: one
   notification per burst, a couple of seconds after the last arrival, naming the file (or
   the count, when there are more than three).

## After updating: re-run setup in the guest

The watcher lives in the agent binary, which only changes when the guest re-runs setup.
In the guest's Terminal:

```
curl -s http://10.0.2.4/.henge/install | sh
```

The new agent takes over on the next login (or relaunch the LaunchAgent). Files shared before
that still arrive — staging is in the app, not the agent — but there is no arrival
notification until the new agent is running.

## How the watcher works, and its limits

`tools/henge-agent.m` watches `~/Henge` two ways: an FSEvents stream (1 s latency) and a
5-second directory poll as a backstop. The poll exists because FSEvents may not fire for
changes the server made to a WebDAV mount — the file arrives from the iPad, not through the
guest's filesystem — so on a WebDAV mount the poll is what usually catches the arrival.

Notifications go through `UNUserNotificationCenter` (permission is asked once, at agent
start). The agent is a bare binary with no app bundle, so the notification center may refuse
it; when it does — or the person declines permission — arrivals fall back to
`osascript display notification`. Either way one notification covers a burst.

Two honest limits:

- The watcher cannot tell a file the guest itself saved in `~/Henge` from one that arrived
  from the iPad, so saving a file in the guest also notifies. Arrivals are coalesced and
  debounced (2 s) to keep that from buzzing.
- A file shared while the extension is killed mid-write leaves a `.part` file behind in the
  group container. The app skips `.part` files when staging; the leftover is harmless.

## Signing: the App Group caveat

The app and the extension both carry the `com.apple.security.application-groups` entitlement
for `group.com.henge.app.shared` — the app's in `Henge.entitlements` and
`Henge.personal.entitlements`, the extension's in `Henge/SendToMac/SendToMac.entitlements`.
Both sides must agree, or `containerURL(forSecurityApplicationGroupIdentifier:)` returns nil
and shares silently go nowhere (the extension cancels the share in that case).

The risk is re-signing: SideStore / AltStore re-signs the app with a personal-team
certificate and keeps the entitlements it can. Whether a personal team can carry an App Group
through that flow is **unverified** — the extension is untested on a device until the user
tries it on the iPad. If shares fail with "The shared container is unavailable", this is the
first place to look.

The CI packager (`ios/scripts/package_ipa.sh`) signs `SendToMac.appex` with its own
entitlements file and refuses to package if the group is missing from the signature, so a
CI-built IPA at least leaves the build with the entitlement intact.

## Clipboard: already there, text only

File sharing is new; clipboard sync already exists upstream and is unchanged by this work:

- **Mac → iPad is automatic.** The agent watches the Mac's clipboard and the app follows it
  onto `UIPasteboard` (`Sharing.followMacClipboard()`).
- **iPad → Mac goes through the paste button by design.** iOS asks for permission whenever an
  app reads the clipboard on its own, so Henge does not poll it; the user taps paste and the
  app sends the text to the Mac (`Sharing.paste(_:)`), or types it when the helper is not running.
- **Text only, both ways.** Images on the clipboard are not synced. To get an image into the
  guest, share the file instead.

## What is verified, and what is not

- `ios/project.yml` parses, the `SendToMac` target is referenced by the app target (which
  embeds it in `PlugIns/`), and the app target excludes the extension's sources.
- The agent's new code is balanced and follows the file's existing patterns.
- **Not verified here:** no Xcode compile, no on-device test, no App Group entitlement check
  under SideStore re-signing. The extension is not proven to work until CI builds it and the
  user shares a file to the iPad Pro M5 and sees it at `~/Henge`.
