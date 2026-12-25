# CHIM Gore for CHIM

This folder is an **optional** version of CHIM Gore for [CHIM](https://github.com/Dwemer-Dynamics/CHIM)
(CHIM 4.0.0 Beta and later, plugin API 1.0). The rest of the repository is the CHIM (Legacy) version
(HerikaServer extension + `SkyrimPlugin/`). Nothing outside `chim4/` is changed or needed by it.

It does the same as the CHIM (Legacy) version: each decapitation or severed limb by the player or a
follower goes into CHIM's memory, CHIM's own after-combat comment hears about the fight's gore, and one
follower may react after the fight (chance, cooldown, minimum gore score).

## Layout

```text
chim4/
  CHIM/Plugins/chim-gore/     server half: CHIM uploads and installs it on connect
    plugin.json               settings, event type, page
    src/                      PHP: ChimGorePlugin (hooks, route), ChimGoreState (policy, log, status)
    migrations/               own table "log" (diagnostics)
    web/                      plugin page: status, counters, diagnostics
  SkyrimPlugin/               CHIMGore.dll for CHIM (CommonLibSSE-NG), talks to CHIM only through CHIM_API
    package/SKSE/Plugins/CHIMGore.ini
  build_package.py            builds chim4/dist/CHIM-Gore-CHIM-<version>.zip
```

## Install

**CHIM:**

1. Install a zip made by `build_package.py` (it holds `SKSE/Plugins/CHIMGore.dll`, `CHIMGore.ini` and
   `CHIM/Plugins/chim-gore/`) as **one** MO2 or Vortex mod. Do not install the CHIM (Legacy)
   `CHIM-Gore.zip` in the same profile: both ship `CHIMGore.dll`.
2. Start the game. CHIM uploads and enables the `chim-gore` plugin on connect.
3. Settings: CHIM menu > **Plugins** in game, or **Server Plugins** > CHIM Gore > **Settings** in the
   CHIM web UI. Status, counters and the diagnostic file: **Server Plugins** > CHIM Gore > **Open**.

**CHIM (Legacy):** unchanged. Use `CHIM-Gore.zip` from the releases as before.

## Build

Windows, Visual Studio 2022, CMake, Ninja, vcpkg with `VCPKG_ROOT` set:

```powershell
cd chim4/SkyrimPlugin
cmake --preset release
cmake --build --preset release
cd ../..
python chim4/build_package.py --dll chim4/SkyrimPlugin/build/release/CHIMGore.dll
```

`CHIM_API.h` belongs to CHIM (GPL-3.0), so it is not kept here. The configure step downloads a pinned
copy (commit and SHA-256 in `SkyrimPlugin/CMakeLists.txt`). To use the one the CHIM mod ships in
`Source/CHIM`, pass `-DCHIM_API_DIR=<that folder>`.

Check the server half with CHIM's author kit, in the DwemerDistro WSL distro:

```text
php /opt/chim/bin/plugins.php pack <repo>/chim4/CHIM/Plugins/chim-gore
```

Versions: `plugin.json`, `SkyrimPlugin/CMakeLists.txt`, `SkyrimPlugin/vcpkg.json` and `kPluginVersion` in
`SkyrimPlugin/src/main.cpp`. `python chim4/build_package.py --check-only` checks that they match.

## How the CHIM (Legacy) parts map to CHIM

| CHIM (Legacy) | CHIM |
|---|---|
| `AIAgentFunctions.logMessage(text, "info_gore")` with a `[gore victim=… killer=… src=…]` marker | `CHIM_API` `sendContextEvent("plugin.chim-gore.gore")` with the fields `victim`, `killer`, `src` and the killer in role `killer` |
| `prerequest.php`: append the gore to CHIM's death line, or store it for everyone nearby | `game.event.received`: the gore becomes a note on CHIM's own kill line for that victim (`core()->events()->annotate()`), otherwise it is stored as its own line. NPCs near the player see it either way. |
| `requestMessageForEligibleActor(…, "instruction", npc)` with a `[chim_gore score=…]` marker, `api/decide.php` and the 120 s token | `CHIM_API` `requestTurn(follower, "plugin.chim-gore.gore", {"score", "heads", "limbs", "events", "details"})`; `plugin.turn.requested` applies chance, cooldown, score and the CHIM-comment overlap and answers with the configured instruction as a full turn, or a skip reason the game shows in debug mode |
| `prompts.php`: add the fight's gore to the `combatend` cue | `promptSection` for turn kind `companion` (CHIM's after-combat comment) |
| `postrequest.php`: remember that CHIM made its own combat comment | The same `companion` section records the time when CHIM writes that comment |
| `plugins.chim_gore_settings` and `index.php` settings form | Manifest `settings` in groups (General, Supported Mods, In Game, After-Combat Reaction), drawn by Server Plugins and the in-game Plugins window. Cooldown times and counters are in `globalStore()`. |
| `plugins.chim_gore_log` | Own table `log` (migration `0001`), trimmed to 2000 rows |
| `api/config.php` (settings for the DLL every 30 s) | `CHIM_API` `pluginSettingBool/Int/Float` and the `SettingsChanged` push |
| `api/status.php` | Route `POST status`, called with `CHIM_API` `callRoute` every 30 s |
| Server discovery (`AIAgent.ini`, `/discover`, `CHIMGore.ini [Server]`) | Not needed: `chim.dll` owns the connection |
| `index.php` status, diagnostic file, log viewer, reset cooldown | `web/index.php` (Server Plugins > **Open**) |

## Differences

- The server no longer rewrites the killer's name from CHIM's kill line. CHIM's own kill line already
  credits the last weapon hit, as `CHIMGore.dll` does.
- Without the server half nothing is tracked: a reaction needs the `plugin.turn.requested` answer, so the
  CHIM (Legacy) fallback "react without the policy" does not exist here. The DLL tracks kills only while
  the `chim-gore` plugin is enabled in CHIM.
- **Restore all defaults** and **Restore default instruction** are the settings form's own **Reset To
  Default** buttons.
- The reaction counter in the status counts lines that were spoken, not requests CHIM queued.

## Tested

- `plugins.php pack`: no warnings. Linked on a CHIM 4.0.0 Beta test server: enabled, with the
  plugin page, the diagnostic file, the `status` route and the turn policy probed there.
- `CHIMGore.dll` (CHIM build) compiles and links with MSVC 2022 and CommonLibSSE-NG at `/W4` with no
  warnings. `.github/workflows/build.yml` does not build `chim4/` yet.
- **Not tested in game.** A follower reacting in Skyrim through CHIM has not been seen yet.
