Obelisk Chamber @VERSION@ (Windows, 64-bit)

A static recompilation of Fire Emblem: Fortune's Weave for PC. The game is not included: you need your own decrypted dump
of the game (update 131072 or 1.2.0), as a folder with exefs/ and romfs/ or as a .nup package.

1. Run ObeliskChamber-launcher.exe and pick your dump (Setup page).
2. Press Set up. On this PC it checks your dump, recompiles the game code into ObeliskChamber.exe and translates the shaders. Nothing else
   needs to be installed. The first run takes a while; you can pause and continue later.
3. Press Play.

On Linux with RecompLauncher, the Windows package can run both setup and play through Proton. Use the same Proton prefix
for both steps. For a folder dump, select the folder containing exefs/ and romfs/ and keep it accessible while playing.
To open the Windows launcher window, run ObeliskChamber-launcher.exe through Proton without arguments. If needed,
the launcher downloads Microsoft WebView2 (about 417 MiB) and verifies it before installation in this prefix.
Allow 1.5 GiB free for first launch. The separate linux-x64 AppImage uses no WebView2.
The Proton GUI checks weekly for tested WebView2 updates in the background. It tries each update on the next
start and keeps the last working version. If the window fails to load, close it and start the launcher again.
Turn off "Check when the launcher starts" in About to disable both launcher and WebView2 update checks.

Updating: close the game, open About in the launcher and press "Update to ...". Then press Restart launcher, and Set up if it asks.
Your saves are kept (save/ for 1.2.0, save-131072/ for 131072). To update by hand, use a new folder and follow "Updating by hand" in the
player guide (docs/PLAYING.md on the project's GitHub page).

Licences: LICENSE.txt, LEGAL.txt and licenses/.
