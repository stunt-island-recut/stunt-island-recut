# Stunt Island shorts

Each film pairs an editable JSON script with a playable Stunt Island film.

| Film | Inspiration | Model | Script |
| --- | --- | --- | --- |
| [Cropduster](CROPDUST.FLM) | The cropduster chase in *North by Northwest* (1959) | Opus 5.5 | [cropdust.json](cropdust.json) |
| [Needle's Eye](ASTRA63.FLM) | *North by Northwest* (1959), reimagined as a flight between two drifting balloons | GPT-6 (Codex) | [cropduster-astra63.json](cropduster-astra63.json) |
| [The Last Span](TRESTLE.FLM) | The burning bridge stunt in Buster Keaton and Clyde Bruckman's *The General* (1926) | GPT-6 (Codex) | [TRESTLE.json](TRESTLE.json) |

## The Last Span

An express crosses a coastal viaduct with a runaway mail train close
behind. A fire breaks out on the middle span. Down below, a tugboat
is about to get a new delivery route.

This 90-second silent comedy uses intertitles and sound effects. The
viaduct is built from 29 suspension bridge sections. The middle section,
engine and mail car follow separate paths during the collapse.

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

The [film builder](../tools/make-film.py) documents the script fields.
The [film format notes](../docs/formats/film.txt) describe the binary packets.
