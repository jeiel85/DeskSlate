# Rules for coding agents

- **This is DeskSlate, a fork of PocketNT**, for using a tablet like a Windows laptop. `origin` is jeiel85/DeskSlate; `upstream` is the
  original, from which we merge and to which nothing is pushed or proposed. Users see the name DeskSlate and the app is `com.jeiel85.deskslate`;
  inside the code the names of PocketNT stay (`com.pocketnt.app`, `libpocketnt.so`, `POCKETNT_*`), so that merges stay easy.
- **Never use the Android emulator.** Test on a real phone, connected with `adb`. Do not install system images or make virtual devices, not even
  for an Android version that no connected phone has: say what could not be tested instead.
- **Leave the phone's settings as they are**, above all *Stay awake* in the developer options (`svc power stayon`, `stay_on_while_plugged_in`): its
  owner turned it on so that the phone does not lock during tests. Never enter or ask for its PIN.
- **No version number has a 4 in it**, in any of its parts. Where the next one would, go on to the 5: 0.2.3 is followed by 0.2.5, 0.2.13 by 0.2.15,
  0.3.x by 0.5.0. This holds for releases, tags and the versions planned in the roadmap.
