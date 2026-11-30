# Contributing

MechControl is maintained by one person. Every issue and pull request is read by a human, so please spend a few minutes of your own on it.

## Issues

- **Write it yourself.** A few sentences in your own words are worth more than a long, polished report from a chatbot. Imperfect English is fine, and using a tool only to translate what you wrote is fine too.
- **Attach the files the form asks for.** `mechcontrol.log` (beside `MechControl.exe`) and `MechControl.exe --diagnose report.json` show what your laptop actually reports. Most model problems can't be looked at without them.
- Issues that read like AI output, or that skip the files, are closed without discussion.

## Pull requests

- **Open an issue first** for anything bigger than a small fix, so we can agree on it before you spend time on it.
- **AI-assisted code is fine.** You are still the author: you must have built and run it, understand every line, and be able to answer review questions yourself. Write the description yourself: what it changes, why, and which laptop you tested it on.
- **EC writes need evidence from real hardware.** Don't add or change a register write without showing where its meaning comes from and that you tested it on your machine. A wrong write can damage a laptop.
- **Don't commit OEM code, firmware or dumps.** The repository is public.
- Build and run the checks before submitting:

  ```powershell
  ./tools/build-native.ps1 -Configuration Release -WithCli -Check
  ```

Pull requests that look machine-written, are untested, or change things nobody asked for are closed without review.
