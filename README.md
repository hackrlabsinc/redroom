<img src="docs/images/logo.svg" width="90" alt="">

# Redroom

A free and open-source photo library and raw developer for Linux.

![The Develop module](docs/images/develop.jpg)

- **Organize** photos with folders, collections, keywords, ratings and a map.
- **Develop** raw files without changing the originals: tone, color, curves, crop, healing, lens blur, HDR and panoramas.
- **Mask** skies, subjects, people and objects with models that run on your computer.
- **Share** your work as exported files, books, slideshows, prints and web galleries.

| | |
| --- | --- |
| ![Library](docs/images/library.jpg) | ![Masks](docs/images/masks.jpg) |
| ![Map](docs/images/map.jpg) | ![Book](docs/images/book.jpg) |

## Try it

You need Linux and [Nix](https://nixos.org/download/) with [flakes](https://wiki.nixos.org/wiki/Flakes) turned on:

```sh
nix run github:hackrlabsinc/redroom
```

The first start takes a while: it builds the app and downloads about 400 MB of models for the masks.

Redroom is new, so keep backups of your photos.

## Contribute

`nix run .#dev` opens the app and rebuilds it on every save, and `nix run .#check` runs all checks. Start with the [architecture](docs/architecture.md), and measure speed as [performance](docs/performance.md) explains.

Redroom is written in [Blood](https://blood-lang.org) with [BloodyUI](https://github.com/hackrlabsinc/bloody-ui).

## License

[GPL 3 or later](LICENSE). © 2026 hackrlabs inc. The models have [their own licenses](docs/models.md), and the photos in the screenshots are [CC0](docs/images/credits.md).
