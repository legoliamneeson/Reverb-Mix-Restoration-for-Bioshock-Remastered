# BioShock Remastered v1.5.1

Set `SpatialAtmos=1` under `[Audio]` in the INI file to enable Windows Spatial Audio. HeightAmbience=65 controls the high-passed ambience sent mainly from the side and rear channels. Set it to 0 for positioned height cues alone. CenterFill=18 adds shared front content when native center audio is silent. Set it to 0 to disable. Restart the game after editing BioshockRemasteredAudioFix.ini.

The FMOD pool supports up to 72 mono sources. Up to 16 use Windows dynamic objects. The remaining voices share speaker channels, with center routing for front-facing sources in the final eight slots. Native center audio folds to the front pair on center output failure. The log reports pool initialization, fallback activity and center output.

Quick turns use angular smoothing and continuous speaker gains. Short gaps and category volume changes are smoothed to reduce clicks.
