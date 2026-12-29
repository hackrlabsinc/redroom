# Redroom

Redroom organizes, develops and publishes photos, with seven modules: Library, Develop, Map, Book, Slideshow, Print and Web. Edits never change the original files, and everything stays on your computer.

It is written in [Blood](https://blood-lang.org), and its window uses [BloodyUI](https://github.com/hackrlabsinc/bloody-ui). It runs on Linux. The code isn't ready for macOS and Windows yet.

## Run it

With [Nix](https://nixos.org) and flakes:

```sh
nix run
```

Redroom keeps its catalog in `~/Pictures/Redroom`. To open another one, pass `--catalog FILE`.

Press Ctrl+K to search all commands. The menus show their shortcuts.

## Files

- **Opens:** raw files that [LibRaw](https://www.libraw.org) supports, DNG, JPEG, PNG, TIFF, HEIF, AVIF, WebP, JPEG XL and PSD.
- **Reads edits of other apps:** `.xmp` files next to photos, and `.xmp` and `.lrtemplate` presets. Results can look different, since Redroom has its own raw processing.
- **Writes edits for other apps:** to `.xmp` files, when you ask for it in the Library menu.

## Online services

The Map module downloads tiles from OpenStreetMap, and asks Nominatim when you search for a place. Nothing else goes online.

## Work on it

| Command | What it does |
| --- | --- |
| `nix run .#dev` | Opens Redroom and rebuilds it on every save |
| `nix run .#check` | Checks types, lints and tests |
| `nix run .#test` | Runs the tests |
| `nix develop` | Opens a shell with everything that a build needs |

[docs/architecture.md](docs/architecture.md) explains the packages and how a photo gets on the screen.

## License

Copyright © 2026 hackrlabs inc.

Redroom is free software under the [GNU General Public License](LICENSE), version 3 or, at your option, any later version. It comes without any warranty. The trained models have [their own licenses](docs/models.md).
