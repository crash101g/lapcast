![LapCast: a wireless second screen for Windows and Linux laptops, from screens you already own](docs/hero.png)

# LapCast

**Your laptop deserves a second screen. You probably already own one.**

**Like Apple Sidecar, but for Windows 11 and Linux laptops, using the screens already in your home.**

LapCast puts your laptop's screen on a Linux PC, an onn 4K Pro streaming box or an AirPlay TV, over Wi-Fi. On a Windows 11 laptop, press **Win+K**, pick a screen, and carry on working on a real extended desktop with sound. On a Linux laptop, pick a screen from a panel button or an app and cast to it, including Samsung TVs and UxPlay receivers over AirPlay.

| From | To | What you get |
|---|---|---|
| **Windows 11 laptop** | A Linux PC or an onn 4K Pro | A true second monitor with Win+K: Extend or Duplicate, 1080p at 60 Hz, sound. Nothing to install on the laptop |
| **Linux laptop** | A Linux PC or an onn 4K Pro | Your screen and sound, with low delay, from a COSMIC panel button or an app window |
| **Linux laptop** | AirPlay TVs and receivers: Samsung TVs, UxPlay, and Fire TVs (not tested yet) | Your screen and sound over AirPlay and AirPlay 2. A TV that asks for a code pairs once, then remembers your laptop |

- **No new hardware.** No dongle, cable or capture card: just the PC, TV box or TV you already have.
- **Nothing to install on a Windows laptop.** It uses the wireless display feature built into Windows, with no admin rights needed.
- **One command each.** `lapcast pc` or `lapcast onn` to receive, or click the LapCast icon on either device. `./lapcast-linux-client build` sets up casting from a Linux laptop.
- **Your whole screen, not a browser tab.** Everything on the laptop's screen goes, with its sound.
- **Reversible.** No root, no flashing. `lapcast uninstall --dry-run` shows what will be removed before you commit.

## See it

| On the Linux PC | On the TV |
|---|---|
| ![LapCast waiting for a connection on a Linux PC](docs/pc-waiting.png) | ![The receiver ready for Win+K on an onn 4K Pro](docs/onn-ready.png) |

<img src="docs/banner.png" alt="The LapCast tile for the TV home screen" width="320">

*The tile LapCast adds to the TV's apps.*

## What LapCast adds

Receiving is done by two excellent open-source receivers: **[AirShow](https://github.com/zitlem/AirShow)** on Linux and **[android-miracast](https://github.com/PanicTitan/android-miracast)** on Android. Casting from Linux is built on **[GNOME Network Displays](https://gitlab.gnome.org/GNOME/gnome-network-displays)**. LapCast makes them easy to live with, and adds what they lack:

- **Smoother video on a Linux PC.** Staying visible in Win+K takes the PC's Wi-Fi off its channel for half of every second. LapCast pauses that while you're connected. In our test, average Wi-Fi delay dropped from about 23 ms to under 3 ms.
- **1080p at 60 Hz on a Linux PC.** AirShow 0.3.0 offers 1080p at up to 50 Hz. LapCast adjusts its own unpacked copy to offer 60.
- **A TV icon.** The Android receiver is made for tablets and has no Google TV tile. LapCast adds one, with no permissions.
- **TV remote support.** The receiver's buttons only respond to touch. LapCast's optional build lets you use them with the remote.
- **Low-delay casting from Linux.** The LapCast Linux Client is GNOME Network Displays with its 500 ms sending delay cut to 100 ms, plus a COSMIC panel applet to pick a screen and cast from the top bar.
- **Reliable casting to the onn from Linux.** Left alone, the onn's Wi-Fi Direct link drops partway through. The client makes the laptop host the link instead.
- **AirPlay from Linux, written from scratch.** The client casts to AirPlay receivers such as UxPlay, and to AirPlay 2 TVs such as Samsung's, with the TV's own pairing code the first time. The pairing and encryption are LapCast's own code ([`linux-client/airplay`](linux-client/airplay)).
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

Casting from a Linux laptop (Ubuntu with COSMIC):

| To | Screen | Sound | How |
|---|---|---|---|
| A Linux PC running `lapcast pc` | Yes, mirrored | Not checked | Miracast |
| onn 4K Pro | Yes, mirrored | Yes | Miracast |
| UxPlay 1.73 and 1.74 on Linux PCs | Yes, mirrored | Yes | AirPlay |
| Samsung Q70 TV | Yes, mirrored | Yes | AirPlay 2, paired with the TV's code once |
| Fire TVs | Not tested yet | Not tested yet | AirPlay 2 |

From Linux, COSMIC can only mirror, not extend, and lip sync hasn't been measured.

That's one PC, one box, one Samsung TV, one Windows 11 laptop and one Linux laptop. Other hardware may work but hasn't been tried. If you test some, please open an issue and say how it went.

## Roadmap

- **More Android devices, especially tablets.** The Android receiver LapCast uses was made with tablets in mind, so this could work, but LapCast has only been tested with the onn 4K Pro. It will depend on the model: the tablet needs Android 6 or later, Wi-Fi Direct, and software that lets it receive wireless displays, which some manufacturers may block.

- **Extending the desktop from Linux**, so the TV or PC becomes a second display instead of a copy of the laptop's screen.

**Not planned: Windows to an Amazon Fire TV.** Wireless display is already built in, so it doesn't need LapCast. On the Fire TV, open **Enable display mirroring**, then press **Win+K** on the laptop and pick it. We used this with a Fire TV Stick 4K; menus and support can vary by model.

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
2. Optional, but recommended (needs a JDK, 17 or newer, and the Android SDK with platform 35 and build-tools 35.0.0):

   ```sh
   ./shortcut/build.sh    # the TV icon
   ./receiver/build.sh    # the receiver with TV remote support; run it second
   ```

   Without the second one, `lapcast onn` installs the original receiver, and you'll need a mouse to change its settings.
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
   - Interface: turn off **Show floating status bar**. The remote version starts with it off.

**Using the remote:** the arrows move a white ring, and OK selects. For the pencil button, press Left from **Open Settings**. While a laptop is connected, the arrows and OK go to the laptop; press Back to open the receiver's settings.

**Already have the original receiver?** Android can't update it to the remote version, because they're signed with different keys. Run `./receiver/build.sh`, then `./lapcast uninstall onn` and `./lapcast onn`. This clears its settings and list of allowed PCs, so do steps 4 and 5 again.

On the laptop, press **Win+K** and pick the box. After the box restarts, run `./lapcast onn` again; it takes about 10 seconds.

### Casting from a Linux laptop

A Linux laptop can cast to `lapcast pc` or to the onn too. Pick the row that matches your desktop, then follow the **[step-by-step instructions](docs/linux-laptop.md)**.

| Your desktop | Use | What you get |
|---|---|---|
| **Pop!_OS or Ubuntu with COSMIC** | LapCast applet | A panel button with a drop-down: pick a screen, cast, stop |
| **Ubuntu with its normal desktop (GNOME)** | LapCast Linux Client | An app window, with the same low delay |
| **Either, without building anything** | GNOME Network Displays | The original app from Flathub, with more lag |

**COSMIC applet or LapCast Linux Client.** One command builds the client, and on COSMIC the applet too:

```sh
sudo apt install git flatpak flatpak-builder python3 appstream appstream-compose
sudo apt install rustup build-essential pkg-config libxkbcommon-dev && rustup default stable   # COSMIC only
git clone https://github.com/crash101g/lapcast
cd lapcast
./lapcast-linux-client build
```

On COSMIC, then add **LapCast** in Settings > Desktop > Panel > Configure panel applets. On other desktops, open **LapCast Linux Client** from your apps.

**GNOME Network Displays:**

```sh
sudo apt install flatpak
flatpak remote-add --user --if-not-exists flathub https://dl.flathub.org/repo/flathub.flatpakrepo
flatpak install --user flathub org.gnome.NetworkDisplays
flatpak run org.gnome.NetworkDisplays
```

- **Tested so far:** mirroring from Ubuntu with COSMIC to the PC, using GNOME Network Displays and an earlier version of the client, and to the onn using the applet. Ubuntu's normal desktop hasn't been tried. Please open an issue to say how it goes.
- **Casting to the onn:** use the applet or the LapCast Linux Client, not GNOME Network Displays. Left alone, the onn hosts the Wi-Fi Direct connection, then stops answering partway through, so the cast fails. LapCast's client makes the laptop host instead, and the onn joins it. It also restores the Wi-Fi region if the laptop's Wi-Fi card has dropped it, which some Intel cards do a minute or two after a cast; without it, the laptop can't host on a 5 GHz channel.
- **Casting to the onn again:** after a cast ends, the onn only listens for a new one about once a minute. A cast started straight away can take up to a minute, and the client retries twice before giving up.
- **AirPlay:** the client also casts to AirPlay receivers that use the original AirPlay screen mirroring, such as [UxPlay](https://github.com/FDH2/UxPlay) on a Linux PC. They're listed with the other displays, marked "(AirPlay)" unless the name already says so. Sound goes too, as uncompressed ALAC (about 1.4 Mbit/s). AirPlay 2 TVs that don't need Apple's FairPlay check, such as Samsung TVs and Fire TVs, are listed too: the first time you cast to one, it shows a code and the client asks for it. The client keeps the pairing keys in its data folder (`~/.var/app/io.github.crash101g.LapCastClient/data/lapcast/airplay-keys`), so later casts need no code; delete a TV's file there to pair it again. Apple TVs aren't listed, because they need FairPlay. Tested with UxPlay 1.73 and 1.74, and a Samsung Q70 TV; Fire TVs aren't tested yet.
- **Delay:** the client waits 100 ms before sending, and the original 500 ms. If it stutters, use `./lapcast-linux-client build --delay 200`. Some lag always remains.
- **Extending** needs a desktop that can share a virtual screen. COSMIC 1.12 can't, so it mirrors. GNOME should offer one.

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
| `lapcast-linux-client check\|build\|run\|applet\|remove` | The client and COSMIC applet for casting from a Linux laptop |

## Troubleshooting

| Problem | Try this |
|---|---|
| Windows asks for a **PIN** for the PC | Cancel and pick it again. Windows couldn't reach the PC over the network and fell back to a method AirShow doesn't support. If it repeats, run `Test-NetConnection <pc-name> -Port 7250` in PowerShell. A VPN can block it |
| The PC isn't listed | `./lapcast check`, then `./lapcast logs pc` |
| The onn isn't listed | `./lapcast onn`. The TV should say "Ready for Windows Win + K" |
| Blurry on the PC | Windows picked a low resolution. Set 1920 x 1080 in Display settings |
| Lag when casting from a Linux laptop | Use the [LapCast Linux Client](#casting-from-a-linux-laptop) |
| Casting from a Linux laptop to the onn fails | Use the [applet or the LapCast Linux Client](#casting-from-a-linux-laptop), wait a minute after the last cast, then cast again. The first cast from a laptop needs accepting on the TV |
| No sound from a Linux laptop | Set the laptop's sound output to **LapCast** (or **Network-Displays**) while casting |
| The remote can't select anything on the onn | Install the [version with TV remote support](#onn-4k-pro) |
| No sound on the onn | Unmute from the pencil button, and pick the wireless display as the sound output in Windows |

If your employer's policy blocks wireless displays, LapCast can't change that, and isn't meant to.

## Security notes

Please read these before you install.

- **`netdev` group:** any program you run can then control the PC's Wi-Fi, such as changing networks.
- **LapCast Linux Client** can talk to the laptop's Wi-Fi software (wpa_supplicant) from its sandbox, to host Wi-Fi Direct connections. It could already control Wi-Fi through NetworkManager, like GNOME Network Displays.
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
- [android-miracast](https://github.com/PanicTitan/android-miracast) by PanicTitan, Apache-2.0. Used unchanged, or with TV remote support added if you run `receiver/build.sh` ([`receiver/tv-remote.patch`](receiver/tv-remote.patch)).
- [GNOME Network Displays](https://gitlab.gnome.org/GNOME/gnome-network-displays) by the GNOME project, GPL-3.0. The LapCast Linux Client is a modified version of it, not made or endorsed by GNOME. It's built on your laptop from the original source and [Flathub's build recipe](https://github.com/flathub/org.gnome.NetworkDisplays), changing the sending delay, name, app ID and icon, adding each display's address to its background service for the applet, making the laptop host Wi-Fi Direct links, and adding AirPlay casting.
- [UxPlay](https://github.com/FDH2/UxPlay) by F. Duncanh and others, GPL-3.0. For AirPlay, the client's build downloads UxPlay's FairPlay key code (`lib/playfair`) from a pinned commit and checks it against fixed checksums.
- [libcosmic](https://github.com/pop-os/libcosmic) by System76, MPL-2.0. The COSMIC applet is built with it.

This repository contains none of these programs. Please don't redistribute the edited AirShow copy: it bundles a Google Cast key with no licence of its own, and GPL-3.0 has source-sharing terms.

## License

LapCast's own scripts, shortcut app, COSMIC applet code and artwork are under the [MIT License](LICENSE). The AirPlay code in [`linux-client/airplay`](linux-client/airplay) is under GPL-3.0-or-later instead, because it becomes part of GNOME Network Displays. AirShow, android-miracast and GNOME Network Displays aren't part of this repository and keep their own licences.

LapCast is a personal project. It isn't affiliated with Apple, Microsoft, onn, Google or the projects above. Built with [Claude Code](https://claude.com/claude-code).
