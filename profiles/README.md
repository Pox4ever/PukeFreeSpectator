# Ready-made game profiles

Settings that suit one game. The viewer uses them by itself while that game runs. A profile only lists what it changes;
everything else stays as the player has it.

```ini
[game]
name=Into the Radius 2
exe=IntoTheRadius2-Win64-Shipping.exe
[settings]
symmetric=0
```

## Use someone's

Copy its text (the whole block above, for example, from a chat or from a file here), start a game, and press "Paste" in the
panel. The text says which game it's for, so it doesn't matter which one is running. A profile can only change the
settings listed below. The ones in this folder come with the program, so those work without pasting.

## Share yours

1. Start the game, choose "This game's own" in the panel and change what you like.
2. Press "Copy", and paste it wherever you want: a chat, a forum, an issue. It holds all settings, so others see what
   you see.

## Add it to the program

1. On GitHub, in this folder, choose "Add file", then "Create new file". Name it after the game, ending in `.ini`.
2. Paste. Check the game's name, and keep only the lines the game needs: whatever isn't listed stays as each player
   has it. Your favourite `presetName`, for example, is better left out.
3. Press "Commit changes", then "Propose changes". GitHub makes the Pull Request; say in it what looked wrong without
   these settings.

A check runs on every Pull Request. To run it yourself: `tests\test_profiles.ps1`.

`exe` is what the game is recognized by; it can hold several names, separated by commas.

## Settings

| Key | Values |
| --- | --- |
| `presetName` | `Off`, `Mild`, `Wide`, `Narrow`, `Strong` or `Custom` |
| `customDeadZone`, `customInside`, `customOutside`, `customCrop` | The sliders, times 100. Only used with `Custom` |
| `symmetric` | 1 shows equally far up and down, 0 sits lower, as the headset's own view does |
| `bothEyes`, `alignSeam`, `undoVignette`, `matchBlur` | The four switches under "Eyes" |
| `fillEdges`, `gammaFix`, `keepUpright` | Blur-fill, gamma fix, level horizon |
