# Better textures for your own copy of Portal 2

Gives the game's world and model textures a new top size, twice as large and with finer detail. It only reads the game's
files and writes the results to a new folder, `portal2_dlc3` or the next free number. The results are made from Valve's
art, so keep them on your PC.

**Not tried in the real game yet.** Start with the preview.

## Set up
1. Install Python 3.10 or later, then run `pip install numpy pillow`.
2. Recommended: download `realesrgan-ncnn-vulkan-20220424-windows.zip` from
   [Real-ESRGAN's releases](https://github.com/xinntao/Real-ESRGAN/releases/tag/v0.2.5.0) and unpack it. It needs no RTX card.

## Use
Look at 12 textures first; this writes `preview.png` and nothing into the game (the game's on the left, improved on the right):
```
python improve_textures.py "C:\Program Files (x86)\Steam\steamapps\common\Portal 2" --upscaler "C:\esrgan\realesrgan-ncnn-vulkan.exe" --preview 12
```
Then run the same line without `--preview 12`. It can take hours. You can stop it at any time; the next run goes on from there.

- In the game, set texture detail to **Very high**, or the new size is not used.
- If the game runs out of memory or stutters, undo with `--remove` and run again with `--max-size 512`.
- Without `--upscaler` it is much quicker, but only sharpens.
- `--only concrete` does just the textures whose path contains that word.

## What stays as it is
Menus, screen effects, particles, cube maps, long animations and textures that are already 1024 or larger.

**Do not use it together with p2-rtx yet.** That mod recognises textures by their contents, so it would not know the new ones.
