# Surround sound in winepipewire

For surround speakers, select the appropriate output profile in PipeWire and
leave Wine on the default output. Wine follows the speaker layout when the
default sink changes. DirectSound supports both side and rear 5.1 layouts,
7.1 Surround and 7.1 Wide.

An explicit speaker choice in winecfg persists across output changes. If an
older prefix still reports stereo on a surround output, open the Audio tab,
select the device under Speaker configuration, choose Automatic and apply.
Reopening winecfg shows the detected layout.

## Virtual surround for stereo headphones

With the native PipeWire driver and a stereo default output, use this Steam
launch option for the game that needs it.

```
WINE_PIPEWIRE_VIRTUAL_SURROUND=1 %command%
```

Wine offers **PipeWire Headphones (Virtual 7.1)** as the default output for
that launch. If the game or prefix already selects a specific output, choose
the default or the virtual endpoint. Select 7.1 or 5.1 speakers in the game
and turn off any other headphone surround effect.

The virtual endpoint advertises 7.1 at 48 kHz. The driver renders multichannel
streams to stereo using the diffuse-field equalized
[MIT KEMAR measurements by Bill Gardner and Keith Martin](https://sound.media.mit.edu/resources/KEMAR.html).
Streams opened as mono or stereo bypass the filter. The option leaves named
hardware endpoints and the desktop audio graph unchanged. Remove the launch
option to disable it.
