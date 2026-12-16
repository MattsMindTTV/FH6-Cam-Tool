# FH6 Cam Tool

In-game camera overlay for Forza Horizon 6 (Steam / PC).

- Adjustable seat/camera position for cockpit, hood, bumper and chase cameras
- Per-car saved settings
- Overlay panel drawn in-game & Hideable by pressing F2/Ins

## Install

1. Close Forza Horizon 6.
2. Download the [DLL](https://github.com/MattsMindTTV/FH6-Cam-Tool/releases/download/V.4/xinput1_3.dll)
3. Copy `xinput1_3.dll` into the game folder (the folder that contains
   `forzahorizon6.exe`).
4. Launch the game from Steam.

That's the whole install.

##

This file creates MediaPC\Cars to store edited camera values in. If you have previously edited these values manually, this tool *should* import the edits and apply the sliders to your edits automatically. This is something that needs more testing to confirm.

This mod DOES NOT allow you to change the FOV. I highly recommend downloading [this mod](https://www.nexusmods.com/forzahorizon6/mods/206) from Nexus, as this is what I've been using since the game has released, and i do not plan on adding FOV adjustments to this tool (unless highly requested)

## Microsoft Store Install

If you bought the game through the Microsoft Store/Xbox, you can still use the file if you change the name to "dxgi.dll". This would just be the name by default, but Anti-Virus is really aggressive about it

## Future Improvements

I'd really like to eventually add a way to adjust the screen shake amount, and allow users to move the overlay around on screen. I'm open to more suggestions on what to add. Create an 'issue' if you'd like something added.

## AI Disclosure

AI has been used entirely for this mod. I know nothing about coding, but knew this had to be possible since the VR mod found on kofi has the ability to move the camera.

## Notes

- If your camera manages to become corrupt, deleting this file should return it to stock/unedited.
- Built for game version 6.498.592.0.
- Logs are written next to the game (`fh6camtool.log`,
  `fh6camtool_startup.log`).
- Windows 10 or 11, 64-bit.
