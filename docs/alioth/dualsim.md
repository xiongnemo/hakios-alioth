# Dual SIM (two physical cards) on alioth -- the community port

From [@edi194](https://github.com/edi194)'s dual-SIM commits
([issue #6](https://github.com/xiongnemo/hakios-alioth/issues/6), 2026-12-09 and 2026-12-10), with the dual-SIM
personality approach of [printlndarling/hakios-thyme](https://github.com/printlndarling/hakios-thyme). **Not tried
here: there is no SIM on our phone.** Everything below is what the contributor reported from their POCO F3, on the
stock CommCenter, with the phone still an iPhone10,3 to iOS.

Off by default: it needs a `MODEM=1` package (the CommCenter library is injected only there) and `dualsim=1` with the
cellular line (`mdm_cc=1`), see [boot-args](boot-args.md#dual-sim-the-community-port-issue-6).

## What the contributor reported

| | |
| --- | --- |
| both cards register | yes (`kRegisteredHome` slot 1, `kRegisteredRoaming` slot 2) |
| two subscriptions | yes (`SimInfo[2]`, two contexts, `isSimPresent/isSimGood = YES`) |
| 5G | yes, both cards register on 5G |
| cellular data | yes, IPv4 on the selected line (over 5G as well) |
| second signal indicator | **unverified**: their first report said yes, but that was an experiment, not code they shipped (see below) |
| SMS send / receive | yes, the inbound context is right per slot |
| per-conversation SIM badge | iOS 16.5 has none (see "Messages" below) |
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

## A fixed label ID per slot (dualsim=1)

From edi194's 469e659, as adapted here. iOS ties a message's line to the subscription's label ID (`IMChat`'s
`lastAddressedSIMID` holds it), and that ID was a new one on every boot: a RAM boot has no data partition, so the SIM
label store iOS keeps is gone each time. So, inside CommCenter only:

- slot 1 always gets the label ID `A1F00000-0000-4000-8000-000000000001`, slot 2 `A1F00000-0000-4000-8000-000000000002`:
  in `CTXPCServiceSubscriptionContext`'s `labelID` getter, in `setLabelID:` and in its `_labelID` ivar (the one its XPC
  encoding reads), so every client gets the same ID;
- CommCenter's XPC handler, `-[CTXPCClientHandler getSimLabel:completion:]`, answers a `CTSimLabel` for those two IDs:
  the ID, the text "Primary" or "Secondary", set up.

The IDs come from the slot alone, not from the card: a card moved to the other slot takes the other slot's ID. On a
kept data partition, conversations keep the IDs they were sent with.

The contributor reported the IDs over XPC (`slot 1 labelID (nil) -> A1F00000-...-0001`, `setLabelID`, `...0001` /
`...0002` per slot, and ChatKit seeing them on conversations). The `CTSimLabel` answer was changed here (iOS 16.5's
`CTSimLabel` has one initializer, `-initWithId:andText:andDidSetup:`) and has not run anywhere yet.

## What the contributor's run had that this repository does not

- `abm_owns=1` (their gate that keeps the kernel's own UIM/DMS provisioning out of the baseband manager's way) and
  `sbmg=1`: in their test line only, with no patch behind them in their tree; a boot without them has not been tried
  yet (their answer, 2026-12-10). Here the kernel still sets up the primary GW session before CommCenter takes over,
  when none is up (`alioth_mdm.c`).

## Corrections to the first report (the contributor's answers, 2026-12-10)

- **The second signal indicator is unverified.** The first report put it in `libhakios.ui.dylib`
  (`_UIStatusBarData setSecondaryCellularEntry:` fed from `STTelephonyStateProvider`), but that was an experiment, not
  code they shipped, and there is no such code in their tree or here. What they can say is that CommCenter reports two
  subscriptions to CoreTelephony; whether SpringBoard draws a second indicator from that is not confirmed.
- **The second card's UIM session** (`Change Provisioning Session`, session type `0x02`, the AID parsed out of
  `Get Card Status`; "without it subscription 1 never registers") **is CommCenter's own request, as far as they
  know**: there is no bridge code for it, the kernel sets up only the primary GW session, and after that the
  `mdm_cc` bridge only forwards QMI. That is an inference from the absence of any session code in their tree, not a
  capture of the request.

## Messages

As the contributor found it:

1. **Settings > Messages was blank.** PreferencesUI never asked the bundle for its class, so a `PSListController`
   with zero specifiers was pushed. With `dualsim=1`, `libhakios.prefs.dylib` substitutes
   `CKSettingsMessagesController` in `-[PSListController controllerForSpecifier:]` when the specifier's bundle is
   `SMSPreferences`. They confirmed it works with `dualsim=1` alone (no probes).
2. **Line selection** is in ChatKit's compose screen, not in Settings (iOS's own behaviour):
   `CKComposeSubscriptionSelectorButton` is created, `-deviceHasMultipleSubscriptions` is 1, and an SMS sent from the
   picked line arrives on the second number.
3. **There is no per-conversation SIM badge in iOS 16.5** (from the 20F66 cache and the classes at run time):
   `CKConversationListCell` has no SIM method or ivar, and its layout no SIM frame. The SIM UI that exists is the
   compose screen's "From:" line, the "Switch SIM card:" row of a conversation's details (`CKDetailsController`), and
   the conversation list's SIM filter (`CKConversationList`).

`simfilter=1` from their 3b2f496 is not taken. It wrote `forceEnableSIMFiltering` into Messages' own preferences
(`com.apple.MobileSMS`), and they saw the compose screen's "From:" selector disappear with it. But in 20F66's ChatKit
that key has one reader, which reads it from another domain (`com.apple.messages`) and only logs "Force enabling
Message SIM Filtering". Whether the list filter is on comes from whether the device has several active
subscriptions, asked once per process. So the write had no reader, and it would have stayed in a kept data
partition after the boot-arg was gone. (This is from reading the 20F66 binaries here, not from a run.)

## Probes (dualsim=2)

`dualsim=2` adds the probes they used, to the console:

- Settings' panes and the Messages page;
- in MobileSMS / MessagesViewService: ChatKit's line selector, the conversations' SIM, which classes carry the SIM UI
  and what the list filter answers, and a dump of those classes to `/var/tmp/hakios-sms.txt` (or the app's own
  `tmp`) 20 s after the start, with numbered console lines; and an answer to Messages' own label requests for the
  two label IDs. The filter probe asks the filter itself, and that first call fixes its answer for the process.
- in CommCenter: which classes have the label methods, 10 s after the start (logged only).

No IMEI, ICCID or phone numbers in this document or in the contributor's reports.

## Credit

The dual-SIM personality library and the approach: printlndarling/hakios-thyme. The UIM session type, the card-2 AID
parsing, the Messages page fix, the label IDs, what iOS 16.5's SIM UI is, and the measurements above: edi194.
