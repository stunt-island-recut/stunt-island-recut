# Stunt Island shorts

Each film pairs an editable JSON script with a playable Stunt Island film.

| Film | Inspiration | Model | Script |
| --- | --- | --- | --- |
| [PelicanBench](PELICAN.FLM) | The pelican riding a bicycle that language models get asked to draw | Opus 5.6 | [PELICAN.json](PELICAN.json), [pelican-models.py](pelican-models.py) |
| [Cropduster](CROPDUST.FLM) | The cropduster chase in *North by Northwest* (1959) | Opus 5.5 | [cropdust.json](cropdust.json) |
| [Needle's Eye](ASTRA63.FLM) | *North by Northwest* (1959), reimagined as a flight between two drifting balloons | GPT-6 (Codex) | [cropduster-astra63.json](cropduster-astra63.json) |
| [The Last Span](TRESTLE.FLM) | The burning bridge stunt in Buster Keaton and Clyde Bruckman's *The General* (1926) | GPT-6 (Codex) | [TRESTLE.json](TRESTLE.json) |
| [The Fowl Guy](FOWLGUY.FLM) | The opening credits of *The Fall Guy* (1982) | — | [FOWLGUY.json](FOWLGUY.json) |

## PelicanBench

Three contestants ride for a jury of ducks. The first is made of boxes,
its wheels included. The second has a proper pelican and a bicycle, but
not in the right places. The third has practiced.

The bicycles, birds, arch, ramp, table and score cards are custom
models. A `.FLM` holds only shape ids and motion, so the shapes are in
the pack [PELICAN.ALL](PELICAN.ALL) and the two files belong together.
The pack holds nothing from the game, which still supplies the island,
ducks, people and sounds. `stunt-film` turns the wheels and cranks with
the model's rotation opcodes, picks one of 24 leg poses per turn, and
flaps the wings with the landing gear channel. The game itself
does not read packs.

PLAYONE needs every resource in the pack. With this one it garbles its
screen while loading. With a complete pack it plays the film up to entry
two, 21 seconds in, and hangs there: the riders move, turn and animate at
once, which does not fit the original's keyframes. The Last Span uses 46
slots, and the original has room for 40. The other films stay within the
[limits of the original](../docs/formats/film.txt). To build a complete
pack, write it to another directory and copy the film next to it:

```sh
python3 tools/make-pack.py ../StuntIsl films/PELICAN.FLM -o /path/to/VAULT/PELICAN.ALL
```

## The Fowl Guy

Lee Mallards does his own stunts. He rides a pickup through a roadblock,
walks the wing of a Pitts Special and takes a five-second fall from a
helicopter. Douglas Boar gets a jetpack. Marker Post gets one line.

The 103-second parody follows the timing of the TV intro. The game's
country tune opens and closes the montage. Music plays on channel 2
so the sirens, explosions and quacks on channel 1 can play over it.

## The Last Span

An express crosses a coastal viaduct with a runaway mail train close
behind. A fire breaks out on the middle span. Down below, a tugboat
is about to get a new delivery route.

This 90-second silent comedy uses intertitles and sound effects. The
viaduct is built from 29 suspension bridge sections. The middle section,
engine and mail car follow separate paths during the collapse.

## Web player

The [web player](https://stunt-island-recut.github.io/film-player/)
includes these films. `catalog.json` holds their title, length and
description, and `thumbs/` a 320×240 picture of each. The build fails if
a film is missing there. The shared `GAME.ALL` of the
[archive mirror](https://github.com/stunt-island-recut/stunt-island-archive)
supplies the game's models and sounds. After adding a film or using new
ones, rebuild it with that repository's `packs.py`.

## Playback and editing

Run these commands from the repository root with the game in
`../StuntIsl`. Substitute another film from the table to play it.

```sh
nix run .#film-player -- films/TRESTLE.FLM ../StuntIsl
```

After editing the script, rebuild the film and inspect its camera cuts
and title cards.

```sh
python3 tools/make-film.py ../StuntIsl films/TRESTLE.json -o films/TRESTLE.FLM
nix run .#film-player -- --dump films/TRESTLE.FLM ../StuntIsl
```

For a film with custom models this writes the `.ALL` pack too. The
model scripts use [tools/model.py](../tools/model.py).

The [film builder](../tools/make-film.py) documents the script fields.
The [film format notes](../docs/formats/film.txt) describe the binary packets.
