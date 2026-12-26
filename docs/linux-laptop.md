# Cast from a Linux laptop

How to show a Linux laptop's screen on a PC running LapCast. Choose your route:

- **[Pop!_OS or Ubuntu with COSMIC](#cosmic-the-panel-applet):** a panel applet
- **[Ubuntu with its normal desktop](#ubuntu-the-lapcast-linux-client):** an app window
- **[Either, without building anything](#no-building-gnome-network-displays):** the original app, with more lag

Not sure which you have? Run `echo $XDG_CURRENT_DESKTOP`.

**First, start the receiving PC.** Set it up as described in the [README](../README.md#linux-pc), then run `./lapcast pc` on it. Both computers must be on the same network.

## COSMIC: the panel applet

**1. Install it on the laptop.** The first build downloads a few GB and can take a while.

```sh
sudo apt update && sudo apt full-upgrade
sudo apt install git flatpak flatpak-builder python3 appstream appstream-compose
sudo apt install rustup build-essential pkg-config libxkbcommon-dev
rustup default stable
git clone https://github.com/crash101g/lapcast
cd lapcast
./lapcast-linux-client build
```

If you already have Rust from rustup.rs, leave out `rustup` and run `rustup update` instead. Don't skip the system updates: older COSMIC versions [crashed the original app as casting began](https://github.com/pop-os/xdg-desktop-portal-cosmic/issues/247).

**2. Add it to the panel.** Log out and back in, then:

1. Open **Settings > Desktop > Panel > Configure panel applets**.
2. Choose **Add applet**, then **LapCast**.
3. Drag it to the end section to put it in the top right corner.

**3. Cast.**

1. Click LapCast in the panel and pick the receiving PC.
2. Choose what to share when COSMIC asks.
3. On the PC, choose **Allow**.
4. For sound, set the laptop's sound output to **LapCast**. It's only listed while casting.

The icon's screen fills in while you're casting. To finish, click it and choose **Stop casting**.

To close the applet, click it and choose **Quit**. It leaves the panel and stops running, along with any cast. It comes back in the same place the next time you log in, or straight away if you open **LapCast Panel Icon** from your apps. To remove it for good, take it out in Settings instead.

## Ubuntu: the LapCast Linux Client

This is the same client without the applet, so it doesn't need Rust. It should also work on other desktops that support screen sharing, but only COSMIC has been tested.

```sh
sudo apt update
sudo apt install git flatpak flatpak-builder python3 appstream appstream-compose
git clone https://github.com/crash101g/lapcast
cd lapcast
./lapcast-linux-client build
```

Then:

1. Open **LapCast Linux Client** from your apps. If it isn't there, log out and back in, or run `./lapcast-linux-client run`.
2. Choose what to share. On GNOME, a virtual screen should give you a second monitor.
3. Pick the receiving PC, then choose **Allow** on it.
4. For sound, set the laptop's sound output to **LapCast**. It's only listed while the client is open.

## No building: GNOME Network Displays

The client above is a modified version of this app. The original waits 500 ms before sending instead of 100 ms, and has no applet.

```sh
sudo apt install flatpak
flatpak remote-add --user --if-not-exists flathub https://dl.flathub.org/repo/flathub.flatpakrepo
flatpak install --user flathub org.gnome.NetworkDisplays
flatpak run org.gnome.NetworkDisplays
```

Use it the same way. Its sound output is called **Network-Displays**. Only one app can cast at a time.

## Looking after the client and applet

| To | Run |
|---|---|
| See what's ready | `./lapcast-linux-client check` |
| Fix stutter or sound dropouts | `./lapcast-linux-client build --delay 200` (50 to 500) |
| Update | `git pull`, then `./lapcast-linux-client build`. `flatpak update` doesn't update it |
| Build only the applet again | `./lapcast-linux-client applet` |
| Remove both | `./lapcast-linux-client remove` |
| Clear leftover build tools | `flatpak uninstall --user --unused` |

**Used LapCast Express before?** This replaces it. Close it, then update as above. The old downloads are reused and Express is removed.

## If something goes wrong

| Problem | Try this |
|---|---|
| The PC isn't listed | Check that `./lapcast pc` is running and both computers are on the same network. A VPN can block it |
| It's listed but won't connect | If the laptop has a firewall on: `sudo ufw allow from <PC's IP address> to any port 7236 proto tcp` |
| No sound | Pick **LapCast** as the sound output again, then restart the program playing sound. Check the PC's volume too |
| No sound from the laptop after casting | Switch its sound output back to its speakers |
| Stutter | Turn off Wi-Fi power saving on the laptop, or connect the PC to the router by cable |
| The applet isn't in the list | Log out and back in, then run `./lapcast-linux-client check` |
| The applet says it couldn't connect | Close the LapCast window if it's open, and check that `./lapcast pc` is running |
| The build fails | Open an issue with the last 30 lines it printed |

Tried it? Please open an issue with your laptop, desktop, and how it went.
