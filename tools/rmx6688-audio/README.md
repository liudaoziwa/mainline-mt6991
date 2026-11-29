# RMX6688 desktop audio

The card uses separate ALSA PCM device numbers: speakers are playback device 0,
and MT6681 microphones are capture device 2. The generic ACP fallback only
finds the speakers. This profile exposes both through PipeWire/WirePlumber.

Requires the MT6685 BBCK5 software-mode fix in the board device tree. Selecting
an input profile alone cannot fix the zero-sample recording caused by EN_BB mode.

Run as the desktop user from this directory:

```sh
sudo install -m 0644 rmx6688.conf /usr/share/alsa-card-profile/mixer/profile-sets/rmx6688.conf
mkdir -p ~/.config/wireplumber/wireplumber.conf.d
install -m 0644 51-rmx6688-audio.conf ~/.config/wireplumber/wireplumber.conf.d/
systemctl --user restart wireplumber
wpctl status
```

Select Built-in Speakers and Built-in Microphones in GNOME Sound, or use
`wpctl set-default <id>` for each node shown by `wpctl status`. The input uses
`hw:0,2`, not the speaker monitor. This configuration belongs to the rootfs;
replacing the rootfs requires reinstalling it. A boot image does not contain it.

To revert, remove the two installed files, restart WirePlumber, and select the
original output profile/default sink again. Recordings and calibration/MTP data
are not changed by installing this profile.
