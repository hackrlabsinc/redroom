# Performance

Measure before and after each change, on the same computer, with nothing else running.

## The engine and files

`bench` opens photos, drags each slider through them and exports them:

```sh
nix develop --command blood build --release --lto full bench.main -o /tmp/bench
nix develop --command /tmp/bench --keep /tmp/before photo.nef    # Before a change
nix develop --command /tmp/bench --against /tmp/before photo.nef # After it
```

The second run also says how far each picture is from the one before. A change that only makes something faster says `same`, or differs by 1 of 255 where the rounding changed. `--only NAME` runs the steps with that name, and `--width 3840` makes the pictures as large as a 4K display. `--jobs` also times what runs once: finding the sky, a subject, people, an object and depth, merging photos, enhancing and the automatic settings. It needs the models, so run it in the development shell.

Keep `--lto full` for comparisons. Without it, a change anywhere can decide whether small functions such as `Table.at8` are inlined, even with `@inline(always)`, and that alone moves the drag of a slider by 10%.

## The app

The app can run a script without a window, and time it:

```sh
nix develop --command blood build --release redroom.main -o /tmp/redroom
nix develop --command /tmp/redroom --catalog /tmp/test.catalog --script steps.txt
```

`import FOLDER` fills a new catalog. `time STEP` prints how long another step takes until everything shows, `drag X Y X Y STEPS` does so for each move of a drag, and `frames COUNT` times drawing. The start of `app/script.blood` lists all steps. `--size 1920x1080` makes the window as large as a 4K display, since there are two pixels per point.

`blood test catalog/speed_tests.blood --tag slow --release --show-output` times a catalog with 50 000 photos.
