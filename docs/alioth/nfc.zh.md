# NFC：读卡

[项目首页](../../README.zh.md) · [English](nfc.md) · [实机截图](gallery.zh.md)

[NFC Reader](https://github.com/xiongnemo/ios-nfc-reader) 在手机上读真卡（2026-12-05）：一张银行卡（它的两个支付应用都读到了）、一张银联卡（连同卡里保存的交易记录）、美国运通、JCB 和万事达卡、一张交通联合卡、一张 ICOCA、
一张 Opal 和一张 Myki。手机的 NFC 芯片是 NXP SN100，由这个移植自己的 NCI 驱动带起来（`/dev/hakios-nfc`，默认开启），App 只读卡片对
任何读卡器都公开的内容。卡号、卡片 ID、车站、终端号和日期已打码。

别的 App 也能读卡：通过苹果的 Core NFC（`NFCTagReaderSession`：ISO 7816 和 FeliCa 卡）。移植里有自己的 nfcd
替身，默认开启（`corenfc=0` 关闭）。NDEF 会话、ISO 15693 卡和读卡弹窗还没有。

从 2026-12-05 起默认用 `nfc=2`。NFC Reader 能逐个读出银行卡上的 EMV 支付应用，读取 Suica、ICOCA、PASMO 等日本交通卡时能显示站名。Myki 只能读卡号。

**只支持读卡。** 不能模拟卡、使用 Apple Pay 或写标签。
