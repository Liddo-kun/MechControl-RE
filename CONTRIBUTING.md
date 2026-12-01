# Contributing

## Issues

Please write issues yourself. Imperfect English is fine, and so is using a tool to translate. AI-written issues get deleted. For bugs and model support, attaching `mechcontrol.log` (beside `MechControl.exe`) helps a lot.

## Pull requests

- **Open an issue first** for anything bigger than a small fix.
- **AI-assisted code is fine**, but you must have built and run it, understand every line, and write the description yourself: what it changes, why, and which laptop you tested it on.
- **EC writes need evidence from real hardware.** Don't add or change a register write without showing where its meaning comes from and that you tested it on your machine. A wrong write can damage a laptop.
- **Don't commit OEM code, firmware or dumps.** The repository is public.
- Run the checks before submitting:

  ```powershell
  ./tools/build-native.ps1 -Configuration Release -WithCli -Check
  ```
