# Dual SIM (two physical cards) on alioth -- the community port

From [@edi194](https://github.com/edi194)'s dual-SIM commit
([issue #6](https://github.com/xiongnemo/hakios-alioth/issues/6), 2026-12-09), with the dual-SIM personality approach
of [printlndarling/hakios-thyme](https://github.com/printlndarling/hakios-thyme). **Not tried here: there is no SIM
on our phone.** Everything below is what the contributor reported from their POCO F3, on the stock CommCenter, with
the phone still an iPhone10,3 to iOS.

Off by default: it needs a `MODEM=1` package (the CommCenter library is injected only there) and `dualsim=1` with the
cellular line (`mdm_cc=1`), see [boot-args](boot-args.md#dual-sim-the-community-port-issue-6).

## What the contributor reported

| | |
| --- | --- |
| both cards register | yes (`kRegisteredHome` slot 1, `kRegisteredRoaming` slot 2) |
| two subscriptions | yes (`SimInfo[2]`, two contexts, `isSimPresent/isSimGood = YES`) |
| 5G | yes, both cards register on 5G |
| cellular data | yes, IPv4 on the selected line (over 5G as well) |
| second signal indicator | yes, the status bar draws the second line |
| SMS send / receive | yes, the inbound context is right per slot |
| per-conversation SIM badge | no, see "Messages" below |
| calls | not tested |
| eSIM | no (`NOT_SUPPORTED`) |

## What makes iOS treat it as a dual-SIM phone

`libhakios.commcenter.dylib` (`devices/redmi-k40/overlays/userland/src/inject_commcenter.c`, printlndarling/hakios-thyme's
file as it is), injected into the stock `CommCenter` of a `MODEM=1` package. With `dualsim=1`, and inside CommCenter's
process only:

- `RegionInfo` answers CH/A (the policy that allows two physical SIMs);
- `GsmRadioPersonality::create` gets hardware configuration 28 (`D53gAP`, the SDX55M personality);
- `getDeviceHardwareConfiguration` answers `D53g` only where CommCenter looks for a carrier bundle's D53g overrides and
  the bundle has them, `D22` otherwise;
- `ProductType` stays `iPhone10,3`.

MobileGestalt itself, its cache and every other program keep the phone's own answers. The offsets are those of iOS
16.5's CommCenter: if the GOT entry does not hold what that build holds, the library leaves it alone and says so.

## What the contributor's run had that this repository does not

- The second card's UIM provisioning session (`Change Provisioning Session`, session type `0x02`, the AID parsed out of
  `Get Card Status`): "without it subscription 1 never registers". It is not in the commit.
- `abm_owns=1` (their gate that keeps the kernel's own UIM/DMS provisioning out of the baseband manager's way) and
  `sbmg=1`: not in this repository; here the kernel still sets up the primary GW session before CommCenter takes
  over, when none is up (`alioth_mdm.c`).
- The second signal indicator, described as "presentation only, from libhakios.ui.dylib": `_UIStatusBarData
  setSecondaryCellularEntry:` fed from `STTelephonyStateProvider -subscriptionInfoForSlot:` / `-isSIMPresentForSlot:`
  (no card in slot 2, no indicator; a card without service, zero-bar dots). The commit's `inject_ui.c` holds only the
  Messages probes.

## Messages

Three separate things, as the contributor found them:

1. **Settings > Messages was blank.** PreferencesUI never asked the bundle for its class, so a `PSListController`
   with zero specifiers was pushed. With `dualsim=1`, `libhakios.prefs.dylib` substitutes
   `CKSettingsMessagesController` in `-[PSListController controllerForSpecifier:]` when the specifier's bundle is
   `SMSPreferences`.
2. **Line selection** is in ChatKit's compose screen, not in Settings (iOS's own behaviour):
   `CKComposeSubscriptionSelectorButton` is created, `-deviceHasMultipleSubscriptions` is 1, and an SMS sent from the
   picked line arrives on the second number.
3. **The per-conversation SIM badge is still missing.** CommCenter gives `imagent` the right
   `CTXPCServiceSubscriptionContext` per slot, and the `IMChat` stores it (`lastAddressedSIMID` equals the context
   UUID), but the chat's `simLabel` / `simLabelID` are `nil`, so ChatKit has nothing to draw. The subscription's label
   ID also looks regenerated on every boot, which matches badges appearing and disappearing across reboots. Their
   next step: a stable label ID in the subscription layer, and ChatKit resolving the SIM ID against it.

`dualsim=2` adds the probes they used for this (Settings' panes and the Messages page, ChatKit's line selector and the
conversations' SIM in MobileSMS / MessagesViewService) to the console.

No IMEI, ICCID or phone numbers in this document or in the contributor's report.

## Credit

The dual-SIM personality library and the approach: printlndarling/hakios-thyme. The UIM session type, the card-2 AID
parsing, the Messages page fix and the measurements above: edi194.
