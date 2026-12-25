# Cast from a Linux laptop

How to show a Linux laptop's screen on a PC running LapCast. Mirroring has been tested from Ubuntu with the COSMIC desktop. LapCast Express (step 4) is new, and its full build hasn't been tested yet.

## 1. Start the receiving PC

Set it up as described in the [README](../README.md#linux-pc), then:

```sh
./lapcast pc
```

Both computers must be on the same network.

## 2. Install the normal app on the laptop

```sh
sudo apt update && sudo apt full-upgrade
sudo apt install flatpak
flatpak remote-add --user --if-not-exists flathub https://dl.flathub.org/repo/flathub.flatpakrepo
flatpak install --user flathub org.gnome.NetworkDisplays
```

Restart the laptop. Don't skip the updates on COSMIC: older versions [crashed this app as casting began](https://github.com/pop-os/xdg-desktop-portal-cosmic/issues/247).

## 3. Cast

1. On the laptop, run `flatpak run org.gnome.NetworkDisplays`.
2. Choose the screen to share.
3. Pick the receiving PC from the list.
4. On the PC, choose **Allow**.
5. For sound, set the laptop's sound output to **Network-Displays**. It's only listed while the app is open.

If the lag doesn't bother you, you're done.

## 4. Optional: try LapCast Express for less lag

Express is the same app, rebuilt on your laptop to wait 100 ms before sending instead of 500 ms. The first build downloads a few GB and can take a while. Close the normal app first.

```sh
sudo apt install flatpak flatpak-builder git python3 appstream appstream-compose
git clone https://github.com/crash101g/lapcast
cd lapcast
./lapcast-express build
./lapcast-express run
```

Then cast as in step 3. You can also open **LapCast Express** from your apps. Only open one of the two apps at a time.

**To compare them,** run a stopwatch on the laptop and photograph both screens together. The difference between the two times is the lag.

| To | Run |
|---|---|
| See what's ready | `./lapcast-express check` |
| Fix stutter or sound dropouts | `./lapcast-express build --delay 200` (50 to 500) |
| Update | `git pull`, then `./lapcast-express build`. `flatpak update` doesn't update Express |
| Remove Express | `./lapcast-express remove` |
| Clear leftover build tools | `flatpak uninstall --user --unused` |

## If something goes wrong

| Problem | Try this |
|---|---|
| The PC isn't listed | Check that `./lapcast pc` is running and both computers are on the same network. A VPN can block it |
| It's listed but won't connect | If the laptop has a firewall on: `sudo ufw allow from <PC's IP address> to any port 7236 proto tcp` |
| No sound | Pick **Network-Displays** again, then restart the program playing sound. Check the PC's volume too |
| No sound from the laptop after casting | Switch its sound output back to its speakers |
| Stutter | Turn off Wi-Fi power saving on the laptop, or connect the PC to the router by cable |
| The build fails | Open an issue with the last 30 lines it printed |

Tried it? Please open an issue with your laptop, desktop, and how it went.
