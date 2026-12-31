# Cellular (a community port, work in progress)

[Home](../../README.md) · [中文](cellular.zh.md) · [Screenshots](gallery.md)

Cellular through the K40's external SDX55 modem -- a SIM, 4G and mobile data -- on a contributor's own K40, with
their port built on kit-v1.7.2 (port and screenshots by `Otávio Henrique` ([@otaviomoraiis](https://t.me/otaviomoraiis) on Telegram),
2026-12-03). Merged into this repository on 2026-12-05, off by default. On our phone, which has no SIM, the kernel
brings the modem up, and since 2026-12-07 iOS's baseband manager in CommCenter boots it too (`Baseband is ready`,
the radio `Online`, before that its updater found no images: the system image had only the `.bbfw` zip). Calls, SMS and mobile data with a SIM are not tried here yet. The device
identifiers in About are blacked out.

To try it: kit 1.11 or later, assembled with `MODEM=1` (it then pulls the modem's firmware from your phone, and fetches and
unpacks iOS's baseband firmware from the IPSW), and boot with `dt_baseband=1 mdm_step=6 mdm_msi=1 mdm_irq=1 mdm_cc=1 sbx=2` (in `boot\settings.txt`).
Such a package starts in airplane mode with Wi-Fi and Bluetooth on (`airplane=1`): turn airplane mode off in Control Center
for the cellular radio.

What contributors report with a SIM once the images are unpacked (the fix kit 1.11 carries, [#6](https://github.com/xiongnemo/hakios-alioth/issues/6)): on
[@edi194](https://github.com/edi194)'s POCO F3, LTE data and SMS both ways in Messages (2026-12-07), on
[@quanliew28](https://github.com/quanliew28)'s POCO F3, LTE data (2026-12-08), in the port author's own build, outgoing and
incoming calls connect (2026-12-08), and with his call-audio patches ([issue #7](https://github.com/xiongnemo/hakios-alioth/issues/7),
2026-12-09) he reports two-way audio on his POCO F3: loudspeaker, earpiece and the call screen's Speaker button. Those patches
are in this repository, off by default (the `voice_*` boot-args, [Call audio](boot-args.md#call-audio-the-community-port-issue-7)),
not tried here (no SIM). Dual SIM: on [@edi194](https://github.com/edi194)'s POCO F3 with two physical SIMs (2026-12-09), both
lines register on the stock CommCenter, also on 5G, with cellular data on the selected line and SMS on both, the line
is picked in Messages' compose screen (iOS 16.5 has no per-conversation SIM badge). That commit is in this repository too, off by default (`dualsim=1`
in a `MODEM=1` package, [Dual SIM](dualsim.md)), not tried here (no SIM). eSIM is answered "not supported". Before kit 1.11, iOS never opened the baseband driver (Settings: "An update is required to use
cellular data"): its updater found no images.

On [@edi194](https://github.com/edi194)'s POCO F3 with a SIM, 2026-12-07: About with the carrier, Settings > Cellular with the data counted, Safari
over LTE (their screenshots, used with their permission, they removed the IMEI and ICCID).

**I cannot test anything cellular here, for real-life reasons.** Cellular stays the community port's: how far it
works is what its author and the people who run it report. Reports with logs are very welcome ([issue #5](https://github.com/xiongnemo/hakios-alioth/issues/5)
has the first try with a SIM through the kit), and fixes come from those who can test them -- applied by hand and
credited as the [project README](../../README.md) says.

## Modem and positioning

The external Snapdragon X55 modem is booted by the kernel over PCIe (MHI, Sahara, QRTR, QMI). GPS, BeiDou, GLONASS, Galileo and QZSS fixes go into iOS's location services, for every app, with assistance (network time, XTRA orbits, a Wi-Fi position) the first fix comes in 41–63 s. About shows the IMEI, Settings has its Cellular row. The cellular code (a community port, above) is merged, off by default, no SIM in our phone.

The modem's GPS (above), and Wi-Fi positioning through Apple's location service.

The [earlier modem notes](../cellular.md) cover the October work. See [Dual SIM](dualsim.md) for the two-line configuration.
