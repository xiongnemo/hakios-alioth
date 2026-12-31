# NFC: reading cards

[Home](../../README.md) · [中文](nfc.zh.md) · [Screenshots](gallery.md)

[NFC Reader](https://github.com/xiongnemo/ios-nfc-reader) reading real cards on the phone (2026-12-05): a bank card (both of its payment
applications), a UnionPay card (with the transaction log it keeps), American Express, JCB and Mastercard cards, a China T-Union card, an ICOCA, an Opal and a Myki. The phone's NFC chip, an NXP SN100, is driven by
this port's own NCI driver (`/dev/hakios-nfc`, on by default), the app only reads what a card shows to any reader.
Card numbers and ids, stations, terminals and dates are pixelated.

Other apps can read cards too, through Apple's Core NFC (`NFCTagReaderSession`: ISO 7816 and FeliCa tags): the
port has its own stand-in for iOS's nfcd, on by default (`corenfc=0` turns it off). NDEF sessions, ISO 15693
tags and the scanning sheet are not there yet.

`nfc=2` has been the default since 2026-12-05. NFC Reader reads EMV payment applications individually and shows station names on Japanese transit cards (Suica, ICOCA and PASMO). For Myki it reads the number only.

**Read only.** Card emulation, Apple Pay and writing tags are unavailable.
