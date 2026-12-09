# Dual SIM (two physical cards) on alioth

State: **working** — two physical cards, both registered, stock CommCenter, no
kernel-side cellular or bars. Identity is still iPhone 10,3 (an iPhone 8), and the
device stays on the original `alioth-boot.img`.

| | |
| --- | --- |
| both cards register | yes (`kRegisteredHome` slot 1, `kRegisteredRoaming` slot 2) |
| two subscriptions | yes (`SimInfo[2]`, two contexts, `isSimPresent/isSimGood = YES`) |
| cellular data | yes, IPv4 on the selected line |
| second signal indicator | yes (status bar draws the second line) |
| SMS send / receive | yes, inbound context is correct per slot |
| per-conversation SIM badge | no — see "Messages" below |
| calls | not tested |
| eSIM | no (`NOT_SUPPORTED`) |

## What makes iOS treat this as a dual-SIM phone

`libhakios.commcenter.dylib` (injected into stock `CommCenter`, see
`overlays/userland/src/inject_commcenter.c`):

- `RegionInfo` -> CH/A (the policy that allows two physical SIMs),
- `GsmRadioPersonality::create` with hardware configuration 28 (`D53gAP`, the SDX55M
  personality the bridge emulates),
- `getDeviceHardwareConfiguration` returns `D53g` only when the caller's lookup list
  contains `D53g`; otherwise `D22`, so nothing else in the system starts guessing that
  this is a D53g iPhone,
- `ProductType` is left at `iPhone10,3`.

The bridge (`kit/`) drives the second card's UIM provisioning session
(`Change Provisioning Session`, session type `0x02`, AID parsed out of
`Get Card Status`); without it subscription 1 never registers.

## Second signal indicator

Presentation only, and it is done from the injected `libhakios.ui.dylib`
(`overlays/userland/src/inject_ui.c`): `_UIStatusBarData setSecondaryCellularEntry:`
is fed from `STTelephonyStateProvider -subscriptionInfoForSlot:` /
`-isSIMPresentForSlot:`. No card in slot 2 means no second indicator; a card with no
service draws zero-bar dots. The slot-2 entry is never a copy of line 1.

## Messages

Three separate things:

1. **Settings -> Messages was blank.** PreferencesUI never asked the bundle for its
   class, so a `PSListController` with zero specifiers was pushed.
   `libhakios.prefs.dylib` substitutes `CKSettingsMessagesController` inside
   `-[PSListController controllerForSpecifier:]` when the specifier's bundle is
   `SMSPreferences`.
2. **Line selection** lives in ChatKit compose, not in Settings (that is stock
   behaviour): `CKComposeSubscriptionSelectorButton` is created,
   `-deviceHasMultipleSubscriptions` is 1, and the selector works.
3. **Per-conversation SIM badge is still missing.** CommCenter hands inbound SMS to
   `imagent` with the correct `CTXPCServiceSubscriptionContext` per slot, and the
   `IMChat` stores it (`lastAddressedSIMID` equals the context UUID). But the chat's
   `simLabel` / `simLabelID` are `nil`, so ChatKit has no label to draw. The
   subscription label ID also looks regenerated per boot, which matches badges
   appearing and disappearing across reboots. Next step is to give the subscription
   layer a stable label ID and let ChatKit resolve the SIM ID to it.

No IMEI/ICCID/phone numbers in this document or in the captures it is based on.

## Boot args

`boot.args` gained `dt_baseband=1 mdm_step=6 mdm_msi=1 mdm_irq=1 mdm_cc=1`; the test
line additionally uses `sbx=2 abm_owns=1 sbmg=1` (see `docs/alioth/boot-args.md`).

## Credit

The dual-SIM personality shim and the overall approach are from
`printlndarling/hakios-thyme`; the UIM session type, card-2 AID parsing and the
ported pieces here are what made a second physical card work on this firmware.
