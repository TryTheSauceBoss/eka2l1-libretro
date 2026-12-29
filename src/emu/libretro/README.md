# EKA2L1 libretro core (N-Gage / Symbian)

This build of EKA2L1 runs as a RetroArch core. It skips the phone menu and starts the game you load.

## Where the files go

```
RetroArch/
├── cores/
│   └── eka2l1_libretro_android.so      (Android; Linux: eka2l1_libretro.so)
├── info/
│   └── eka2l1_libretro.info
└── system/
    └── eka2l1/                         <- copy the whole folder from this package
        ├── resources/                  shaders, MIDI banks (shipped)
        ├── patch/                      replacement phone DLLs (shipped)
        ├── compat/                     per-game fixes (shipped)
        ├── scripts/                    built-in game patches (shipped)
        ├── firmware/                   <- YOUR phone dumps go here
        │   ├── NGAGE.rom               N-Gage / N-Gage QD ROM (for N-Gage 1.0 games)
        │   ├── N95.rom + N95.rpkg      an S60v3 FP1 phone (for N-Gage 2.0 / SIS games)
        │   └── *.vpl (+ its .fpsx)     or a firmware package instead of ROM + RPKG
        ├── licenses/                   <- N-Gage 2.0 licence files (.ng2l), optional
        └── data/                       created by the core: installed phones, drives C/D/E
```

On Android, RetroArch's folders are under `/storage/emulated/0/RetroArch/` by default (check *Settings → Directory* for the system folder).

Firmware is installed the first time you start a game after dropping it into `firmware/`; a `.installed` file is written next to it so it is not installed again. A ROM and RPKG with the same name are installed together; if there is only one RPKG in the folder, it is used for any ROM that needs one.

## What you can load

| File | What happens |
|---|---|
| `.zip` / `.7z` | N-Gage 1.0 game card (the `System` folder must be at the root of the archive). Mounted as drive E: and started. |
| `.app` | The `.app` inside an extracted card folder (`<card>/System/Apps/<Game>/<Game>.app`). The card folder is mounted as E:. |
| `.sis` / `.sisx` | Installed on the first load, then launched. Later loads start the installed game. |
| `.n-gage` | Copied to `E:\N-Gage\` and the N-Gage 2.0 app is started (install the N-Gage app's `.sis` first). |
| `.eka2l1` | A small text file that starts something already installed: `uid=0x20001234` or `app=Game Name`, and optionally `device=RM-159`. |

If the card folder name contains its MMC ID (`xxxxxxxx-xxxxxxxx-xxxxxxxx-xxxxxxxx`), it is used for the copy protection check.

## Device choice

*Device* (core option) is **Auto** by default: N-Gage 1.0 cards boot an N-Gage (NEM-4 / RH-29) or another S60v1/v2 phone; SIS, `.n-gage` and N-Gage 2.0 games boot an S60v3 FP1/FP2 phone first. Pick a number to force the Nth installed phone.

## Controls (defaults, all remappable in core options)

| RetroPad | Phone key |
|---|---|
| D-pad / left stick | Navigation keys |
| A | 5 |
| B | 7 |
| X | OK (Fire) |
| Y | 9 |
| L / R | * / # |
| L2 / R2 | 1 / 3 |
| L3 / R3 | 0 / Clear |
| Start / Select | Left soft key / Right soft key |

A keyboard also sends 0–9, `*`, `#`, Backspace (Clear), F1/F2 (soft keys). Touch/mouse goes to touch screen phones.

## Not supported (yet)

- Save states, rewind and run-ahead (in-game saves work; they are kept in `data/`).
- Reset: close the content and load it again.
- Text entry: the game gets its default text (or "Player").
- Camera, microphone, GPS.
