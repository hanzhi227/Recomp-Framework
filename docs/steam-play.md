# Steam Play: NightSight Recomp (NSR)

Starting a recomp from the game's own Steam entry.

Steam for Mac has Steam Play compatibility tools switched off; [NotProton](https://github.com/NotProtonNot/NotProton)
switches them on. `tools/nsr.py` registers one tool, **NightSight Recomp (NSR)**, for any number of recomps. Choose it
for a game (Properties > Compatibility > Force the use of a specific Steam Play compatibility tool) and Play on the
game's own library entry starts the native app on the Windows release Steam installed, with playtime, presence and
the Steam overlay.

```
python3 tools/nsr.py install
python3 tools/nsr.py add --appid 379720 --app /Applications/DOOM.app --pass-paths --exe 'doomx64*.exe' --force-exe DOOMx64vk.exe
python3 tools/nsr.py list
```

- `--pass-paths` starts the app as `app <exe> <game folder>`, which Recomp-Framework apps take (with `rt_game.image`,
  the bundled image replaces the exe Steam passes); without it the app only gets the game's own arguments.
- `--exe` is the exe Steam starts as the game (anything else it runs first, such as redistributable installers,
  finishes at once); `--force-exe` always passes one exe from the game folder.
- NotProton plugins in `~/Library/Application Support/notproton/plugins/*.conf` that are switched on for the game are
  applied as NotProton's own launcher does: `inject` loads the plugin's dylib after Steam's overlay, `env` lines and
  `NOTPROTON_ENV_<NAME>` options set variables, and `depends`, `requires` and `tools` (the tool's name is `nsr_proton`;
  `nsr`, its earlier name, matches too) are honoured.
- A game's environment (plugin switches such as `NOTPROTON_<ID>=1`, runtime settings) is set with
  `nsr.py set-env --appid <id> NAME=value ...` and kept in games.conf. Leave the game's Steam launch options empty:
  Steam for Mac starts a launch with options as `env VAR=value <tool>`, which fails ("OS Error 260") for any
  compatibility tool other than NotProton's own.
- The tool's ID is `nsr_proton`. Steam for Mac maps a game's Steam Auto-Cloud rules for Windows paths (Saved Games,
  Documents, AppData) into the tool's prefix, `steamapps/compatdata/<appid>/pfx/drive_c/users/steamuser`, only for a
  tool whose name contains "proton", and skips every rule otherwise. A port whose Windows release syncs saves with
  Auto-Cloud saves into that prefix to share them with Windows. `nsr.py install` moves an install from before this
  (ID `nsr`) over: its games, and Steam's per-game tool choices when Steam is closed.
- Each launch is logged to `~/Library/Logs/nsr_proton.log`. Games live in `compatibilitytools.d/nsr_proton/games.conf`,
  one line each.

## Sharing one save with Windows

For a game with `auto_cloud_account_save` (one save file in a folder per Steam account). It is off until the player
turns it on, and needs all of these:

- Steam for Mac with NotProton: without it Steam skips a Windows game's Auto-Cloud rules on a Mac.
- The Windows release installed by Steam for Mac, registered with `nsr.py add`, with NightSight Recomp (NSR) chosen as
  its compatibility tool, and Steam Cloud on in the game's Steam properties.

Turn it on, then press Play in Steam (`set-env` replaces the game's whole environment, so repeat what `nsr.py list`
shows for it):

```
python3 tools/nsr.py set-env --appid <id> <PREFIX>_STEAM_SAVES=1
```

Steam downloads the cloud's save before the game starts. What happens then depends on what is there:

| This Mac | Steam Cloud | |
|---|---|---|
| a save | a different save | The player chooses one, or "Not Now" |
| a save | none | The player is asked whether to share it, or "Not Now" |
| none | a save | The game uses it |
| the same save | the same save | Shared, with nothing to ask |
| none | none | Nothing: the game uses this Mac's folder until there is a save |

A save file of only zeros counts as none: some games make it before there is any progress. A save with nothing after a
small header (`auto_cloud_unstarted_size`) looks like a game that hasn't been started. When only one of two saves does,
the question says which, and that the progress is most likely in the other. When neither save has more than that, and
they aren't the same, nothing is shared or changed.

Before anything is replaced, both saves are copied to `<data folder>/save-backups/<date>-<letters>/`, as
`this-mac-<file>` and `steam-cloud-<file>`; the Mac's whole folder is kept there too, as `this-mac-folder`. Nothing
removes these. To go back to one, quit the game, turn sharing off as below, start the game once, quit it, and copy the
backup over the save in the app's `Saved Games` folder, under the save's own name.

Once shared, the game also uses that save when it is started outside Steam; Steam uploads the changes the next time it
starts the game. If the save changed on both sides by then, Steam's own window asks which one to keep, and it keeps no
copy of the other. `<PREFIX>_STEAM_SAVES=0` turns sharing off: this Mac gets its own copy, and the cloud keeps its own.

`win64/tests/autocloud_test.c` checks all of this with made-up files.
