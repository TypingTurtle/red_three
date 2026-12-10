# config/<disc ID>/

One folder per release of the game, read by r2recomp when the build recompiles that release's
`main.dol` (CMake: `-DR2_GAME=<disc ID>`):

- `symbols.txt`: names for functions, by address
- `hooks.txt`: what the runtime replaces or marks, by name or address
- `layout.txt`: where the executable keeps its zlib-packed main code

`GLRE64` (USA) is the only release ported so far. The other releases of Rebel Strike (`GLRP64`
Europe, `GLRF64` France, `GLRD64` Germany, `GWXJ13` Japan) have the same code at other
addresses: their folders are generated from the USA one and that release's disc by
`tools/region_map.py`, then checked by hand. Until a release's folder exists, CMake stops with
a message saying so. The steps are in [docs/REGIONS.md](../docs/REGIONS.md).
