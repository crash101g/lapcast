![LapCast: a wireless second monitor for Windows 11, from screens you already own](docs/hero.png)

# LapCast

**Your laptop deserves a second screen. You probably already own one.**

**Like Apple Sidecar, but for a Windows 11 laptop, using a Linux PC or TV box as the second screen.**

LapCast turns a Linux PC or an onn 4K Pro streaming box into a wireless second monitor for a Windows 11 laptop. Press **Win+K**, pick a screen, and carry on working. It's a real extended desktop with sound, not a shared browser tab.

- **Nothing to install on the laptop.** It uses the wireless display feature built into Windows, with no admin rights needed.
- **A true second monitor.** Extend or Duplicate with Win+P, at 1080p and 60 Hz, with audio.
- **No new hardware.** No dongle, cable or capture card.
- **One command each.** `lapcast pc` or `lapcast onn`, or click the LapCast icon on either device.
- **Reversible.** No root, no flashing. `lapcast uninstall --dry-run` shows what will be removed before you commit.

## See it

| On the Linux PC | On the TV |
|---|---|
| ![LapCast waiting for a connection on a Linux PC](docs/pc-waiting.png) | ![The receiver ready for Win+K on an onn 4K Pro](docs/onn-ready.png) |

<img src="docs/banner.png" alt="The LapCast tile for the TV home screen" width="320">

*The tile LapCast adds to the TV's apps.*

## What LapCast adds

The hard work is done by two excellent open-source receivers: **[AirShow](https://github.com/zitlem/AirShow)** on Linux and **[android-miracast](https://github.com/PanicTitan/android-miracast)** on Android. LapCast makes them easy to live with:

- **Smoother video on Linux.** Staying visible in Win+K takes the PC's Wi-Fi off its channel for half of every second. LapCast pauses that while you're connected. In our test, average Wi-Fi delay dropped from about 23 ms to under 3 ms.
- **1080p at 60 Hz on Linux.** AirShow 0.3.0 offers 1080p at up to 50 Hz. LapCast adjusts its own unpacked copy to offer 60.
- **A TV icon.** The Android receiver is made for tablets and has no Google TV tile. LapCast adds one, with no permissions.
- **Checked downloads.** Both receivers are pinned to a known checksum. Anything else is refused.
- **Plain-English checks.** `lapcast check` tells you what's ready and what to fix.

## Tested on

| | Linux PC | onn 4K Pro |
|---|---|---|
| System | Pop!_OS 24.04 (COSMIC), Intel AX200 Wi-Fi | Android 14 |
| Appears in Win+K and connects | Yes | Yes |
| Extend at 1080p, 60 Hz | Yes | Yes |
| Duplicate | Yes | Yes |
| Sound | Yes | Yes |
| Disconnects and reconnects | Yes | Yes |

That's one PC, one box and one Windows 11 laptop. Other hardware may work but hasn't been tried. If you test some, please open an issue and say how it went.

## Roadmap

- **More Android devices, especially tablets.** The Android receiver LapCast uses was made with tablets in mind, so this could work, but LapCast has only been tested with the onn 4K Pro. It will depend on the model: the tablet needs Android 6 or later, Wi-Fi Direct, and software that lets it receive wireless displays, which some manufacturers may block.

**Not planned: Amazon Fire TV.** Wireless display is already built in, so it doesn't need LapCast. On the Fire TV, open **Enable display mirroring**, then press **Win+K** on the laptop and pick it. We used this with a Fire TV Stick 4K; menus and support can vary by model.

Tried it on a tablet? Please open an issue with the model, Android version and what happened.

## Get started

**You need** a Windows 11 laptop that supports wireless displays, plus either:
- a Linux PC with a Wi-Fi card that supports Wi-Fi Direct (P2P), using NetworkManager with wpa_supplicant and avahi. The laptop and PC must be on the same network; or
- an onn 4K Pro, and a Linux PC with `adb` to set it up.

```sh
git clone https://github.com/crash101g/lapcast
cd lapcast
./lapcast check
```

### Linux PC

```sh
sudo usermod -aG netdev $USER    # lets AirShow announce the PC to Windows; read the security notes first
./lapcast pc                     # the first run downloads and prepares AirShow
./lapcast launcher               # optional: adds LapCast to your app list
```

On the laptop, press **Win+K** and pick the PC. Choose **Allow** on the PC the first time. For 60 Hz, set 1920 x 1080 in Windows Display settings, then 60 Hz under Advanced display.

### onn 4K Pro

1. On the box, turn on Developer options and USB debugging, and note its IP address.
2. Optional, for the TV icon: `./shortcut/build.sh` (needs a JDK and the Android SDK).
3. Then:

   ```sh
   echo 192.168.x.x > onn-address
   ./lapcast onn
   ```

4. Accept **Allow USB debugging?** on the TV. It can appear twice: once for your PC, and once for the receiver app, which starts its own helper that way.
5. In the receiver's settings, before connecting a laptop:
   - Network, Security & Discovery: turn on **Connection access control**, so unknown PCs have to ask
   - Custom > Display: set **Preferred refresh rate** to 60 Hz
   - General & Display: turn on **Remember sound**, then turn sound on from the round pencil button. The app starts muted.
   - Interface: turn off **Show floating status bar**

On the laptop, press **Win+K** and pick the box. After the box restarts, run `./lapcast onn` again; it takes about 10 seconds.

### Casting from a Linux laptop

A Linux laptop can cast to `lapcast pc` too. **[Step-by-step instructions](docs/linux-laptop.md)** cover setup, sound and fixes. Choose either sender:

| | GNOME Network Displays | LapCast Express |
|---|---|---|
| What it is | The normal app, from Flathub | The same app, rebuilt on your laptop to wait less before sending |
| Built-in sending delay | 500 ms | 100 ms, or 50 to 500 if you choose |
| Setup | Quick download | Downloads a few GB of build tools and compiles |
| Best for | Trying it out, and the steadiest picture | Possibly less lag, with more risk of stutter |
| Status | Mirroring works from Ubuntu with the COSMIC desktop | New: the full build and the improvement haven't been tested yet |

**Start with the normal app.** If it works but lags, try Express. You can keep both, but only open one at a time.

```sh
# GNOME Network Displays
flatpak remote-add --user --if-not-exists flathub https://dl.flathub.org/repo/flathub.flatpakrepo
flatpak install --user flathub org.gnome.NetworkDisplays
flatpak run org.gnome.NetworkDisplays
```

```sh
# LapCast Express
sudo apt install flatpak flatpak-builder git python3 appstream appstream-compose
git clone https://github.com/crash101g/lapcast
cd lapcast
./lapcast-express build
./lapcast-express run
```

With either one, start `./lapcast pc` on the receiving PC, choose the screen to share on the laptop, pick the PC, and choose **Allow** on the PC. For sound, set the laptop's sound output to **Network-Displays**.

- **If Express stutters**, build it again with a longer delay: `./lapcast-express build --delay 200`.
- **Some lag will remain.** Encoding, Wi-Fi and the receiver's own 100 ms buffer all add to it. Both senders run at 30 Hz.
- **Extending** needs a desktop that can share a virtual screen. COSMIC 1.12 can't, so it mirrors.
- **To remove Express**, run `./lapcast-express remove`. The normal app stays.

## Commands

| Command | What it does |
|---|---|
| `lapcast check` | Shows what's ready. Changes nothing |
| `lapcast pc [--fullscreen]` | Start receiving on this PC |
| `lapcast onn` | Start receiving on the onn |
| `lapcast stop [pc\|onn]` | Stop receiving |
| `lapcast logs [pc\|onn]` | Recent log lines |
| `lapcast launcher` | Add LapCast to the app list |
| `lapcast uninstall [pc\|onn] [--dry-run]` | Undo it all |
| `lapcast-express check\|build\|run\|remove` | The low-delay sender, used on a Linux laptop |

## Troubleshooting

| Problem | Try this |
|---|---|
| Windows asks for a **PIN** for the PC | Cancel and pick it again. Windows couldn't reach the PC over the network and fell back to a method AirShow doesn't support. If it repeats, run `Test-NetConnection <pc-name> -Port 7250` in PowerShell. A VPN can block it |
| The PC isn't listed | `./lapcast check`, then `./lapcast logs pc` |
| The onn isn't listed | `./lapcast onn`. The TV should say "Ready for Windows Win + K" |
| Blurry on the PC | Windows picked a low resolution. Set 1920 x 1080 in Display settings |
| Lag when casting from a Linux laptop | Try [LapCast Express](#casting-from-a-linux-laptop) |
| No sound from a Linux laptop | Set the laptop's sound output to **Network-Displays** while casting |
| No sound on the onn | Unmute from the pencil button, and pick the wireless display as the sound output in Windows |

If your employer's policy blocks wireless displays, LapCast can't change that, and isn't meant to.

## Security notes

Please read these before you install.

- **`netdev` group:** any program you run can then control the PC's Wi-Fi, such as changing networks.
- **AirShow** also opens AirPlay, Google Cast, DLNA and a small web page to your local network while it runs. Close it when you're done.
- **Network adb** must stay on for `lapcast onn`. Never approve a debugging prompt you didn't cause.
- **The Android receiver** gets adb access to its own box, which is broad control. It's a young project.
- **No full audit.** We skimmed both projects' own code and found no unexpected internet connections. AirShow's bundled UxPlay code wasn't reviewed.

## Uninstall

```sh
./lapcast uninstall --dry-run    # see what it will do
./lapcast uninstall
sudo gpasswd -d $USER netdev     # then log out and in
```

On the onn, finish with Developer options > **Revoke USB debugging authorizations**. Restart the PC to clear the Wi-Fi Direct name AirShow leaves behind.

## Credits

- [AirShow](https://github.com/zitlem/AirShow) by zitlem, GPL-3.0. LapCast downloads it and edits its own local copy ([`lib/patch-airshow.py`](lib/patch-airshow.py)): the 60 Hz mode, and the title on the waiting screen.
- [android-miracast](https://github.com/PanicTitan/android-miracast) by PanicTitan, Apache-2.0. Used unchanged.
- [GNOME Network Displays](https://gitlab.gnome.org/GNOME/gnome-network-displays) by the GNOME project, GPL-3.0. LapCast Express downloads its source and [Flathub's build recipe](https://github.com/flathub/org.gnome.NetworkDisplays), then changes one line: the sending delay.

This repository contains none of these programs. Please don't redistribute the edited AirShow copy: it bundles a Google Cast key with no licence of its own, and GPL-3.0 has source-sharing terms.

## License

LapCast's own scripts, shortcut app and artwork are under the [MIT License](LICENSE). AirShow, android-miracast and GNOME Network Displays aren't part of this repository and keep their own licences.

LapCast is a personal project. It isn't affiliated with Apple, Microsoft, onn, Google or the projects above. Built with [Claude Code](https://claude.com/claude-code).
