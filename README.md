![Hold to Skip prompt with the Xbox A button](screens/Xbox_A.png)
![Hold to Skip prompt with the Enter key](screens/PC_Enter.png)

I fidget my controller during cutscenes. Red Dead skips cutscenes if you hit A. That sucks.

This mod just moves that functionality to the pause screen. Instead of A, now hit Start to Pause, and hold A for 1 second.

Simple mod that claude vibed for me. Code is hosted on github at https://github.com/tstambaugh92/RedDeadNoSkipCutscene. Licensed to do whatever your heart desires, I do not care.

It requires RedHook. Tested using the newest version as of December 29th 2026.
To install, drop PauseToSkip.red in the same folder as RDR.exe, same as most RedHook mods. Uninstall by deleting.

Building:
Built on linux with build.sh. It's a windows cross compile (`mingw-w64-gcc` on Arch), so I imagine building with MinGW on Windows should be just as simple, but it is untested.

Tested using the Steam version of Red Dead Redemption running through Proton GE 11.17 (x86). Should work anywhere RedHook does, but untested. Feel free to report bugs on Github, I'm less likely to see it on Nexus. 
