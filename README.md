<p align="center">
  <img src="assets/icon.png" alt="PS5 Trophy Manager icon" width="96"/>
</p>

<h1 align="center">PS5 Trophy Manager</h1>

<h3 align="center">A trophy manager for jailbroken PS5 consoles, with a web panel and an optional desktop app.</h3>
<h4 align="center">(Unlock, lock, back up and move your PS4 and PS5 trophies.)</h4>

<p align="center">
  <a href="https://github.com/tmghd272/PS5-Trophy-Manager/releases"><img src="https://img.shields.io/github/downloads/tmghd272/PS5-Trophy-Manager/total?label=total%20downloads" alt="Total downloads"/></a>
</p>

---

## Preview

<img src="assets/web.png" alt="Web panel on the PS5" width="100%">

<img src="assets/app.png" alt="Desktop app" width="100%">

---

## Requirements

- A jailbroken **PS5** with an ELF loader. Only PS5 systems are supported for now; PS4 games played on a PS5 work, PS4 consoles don't
- Tested on firmware 14.42
- The desktop app is optional. Everything can be done from the web panel

---

## Features

- Unlock single, selected or all trophies on PS4 and PS5 games
- Lock trophies again, or reset a game to 0%
- Customize trophy unlock dates, or remove them
- Progress on PS5 trophies that have it, such as `74% (74/100)`, and completion percentages on the game list
- Marks trophies that need a game update before they can be read
- Search trophies by name, description, group, date, grade or locked/unlocked
- Back up, restore, export and import trophy states, and revert to the original
- **Backup Library** listing every saved backup, including games that are no longer listed, with multi-select
- Copy trophies from one account to another, with a warning when the accounts differ
- **Copy to USB** from the web panel, with restore and delete for backups on the drive
- The desktop app reconnects on its own when the payload comes back
- Launch and exit games
- Web panel for a phone, PC or the PS5 browser, with a home screen tile

---

## How it works

- A payload runs on the PS5 and reads and writes the console's trophy files
- It serves the web panel at `http://<PS5 IP>:2727/`, for a phone, a PC or the PS5 browser. If that port is taken it uses the next free one, and the start-up notification shows the address
- The desktop app, if you want it, connects to the same payload over your network

---

## Installation and Setup

1. Download the payload from the Releases page, or build it yourself
2. Send `ps5_trophy_server.elf` to your console's ELF loader (port 9021)
3. Open the web panel from the home screen tile, or from a browser using the address in the notification

To use the desktop app instead, open it, enter your PS5's IP address and press **Connect**. Its **Inject Payload** button can also send the payload for you.

Open a game once on an account before importing trophies into it. An imported PS4 game shows on the home screen after you launch it.

---

## Building

- Payload: install [ps5-payload-dev/sdk](https://github.com/ps5-payload-dev/sdk) (a current build) and npm, then run `PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk payload/build.sh`
- App: build the payload first so it is bundled, then run `dotnet publish app/TrophyManager.csproj -c Release`

---

## Misc

- [PS5 Suite](https://github.com/manos555555/PS5-Suite) by manos555555: the base of this project, with unused features removed
- ps5-payload-manager by itsPLK: home screen tile method
- AniketosHEN 2.x (GPL-3.0): trophy call signatures
- [ps5-web-browser-fullscreen](https://github.com/owendswang/ps5-web-browser-fullscreen) by owendswang (GPL-3.0): browser fullscreen
- Licensed under GPL-3.0

---

## Disclaimer

Tested and works with PSN, but use it at your own risk. Changing trophies can get your account or console banned.

###### Created with C# (Avalonia) and C
