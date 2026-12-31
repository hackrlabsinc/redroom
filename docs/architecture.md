# Architecture

Redroom is a photo library and raw developer. It is written in [Blood](https://blood-lang.org) 0.0.26, and its window uses [BloodyUI](https://github.com/hackrlabsinc/bloody-ui).

| Package | Owns |
| --- | --- |
| `engine` | Everything that develops a photo. No files and no window. |
| `codec` | Photo files: opening, metadata, XMP, and encoding. Its C code calls LibRaw, libheif and Lensfun. |
| `vision` | The [trained models](models.md) that find skies, subjects, people, objects and depth. Its C code calls ONNX Runtime. |
| `catalog` | The library, in one SQLite file: photos, folders, collections, keywords, presets, settings and history |
| `lettering` | Text as pixels, for watermarks and pages. Its C code calls Fontconfig, HarfBuzz and FreeType. |
| `app` | The window, and the background tasks that open and render photos |

A package only uses the ones above it.

## How a photo gets on the screen

1. `codec.open` decodes the file to an `engine.Source`: linear light with the primaries of Rec. 2020, upright, and balanced for the white that the camera chose.
2. `engine.Developer` keeps that source and the results of slow steps. `render` applies an `engine.Settings` and returns pixels for the screen, with a histogram and the `Geometry` that maps between the source and the result.
3. The window uploads the pixels with `ui.Window.replace_image`.

Steps 1 and 2 run on background tasks. The window's `on` sends a job through a channel, and the function that `bloodyui.run_with` calls before each frame collects the results. A newer job for the same purpose replaces an older one that hasn't started.

Files open on tasks of their own (`run_opener`), so that the task that renders (`run_develop`) never waits for one. When nothing on the screen waits, they also open the photos next to it, and the window keeps their pictures (`Previews.kept`), so that going there needs no render. Up to 4 photos stay open, in at most 1.2 GB or a quarter of the free memory.

Thumbnails are kept next to the catalog. Those in view come first. While nothing else happens, `run_warm` makes the missing ones of the list.

`run_wake` passes the results on to the window and wakes it. An input draws the view before `before_frame` runs, so a change that `before_frame` makes by itself has to be part of `Shown`, or it stays off the screen until something else changes.

`Developer.wanted_selections` says what a render needs to find in the photo, such as its sky. `vision.supply` finds that before the render and hands it over with `Developer.supply`. The engine finds the rest by itself, with simpler methods. For the photo on the screen, another task finds it (`run_finds`), so that the sliders keep working: the photo first shows without those masks, and again with them. The masking tool opens the models ahead, and they close after about two minutes without use. Each photo keeps what was found until its spots change.

Positions of masks, spots and guides go from 0 to 1 across the source, so they stay on the same part of the photo when the crop or transform changes. Sizes are fractions of the longer side of the source.

## The order of the engine's steps

Spots and red eyes, lens and geometry (one resampling to the size of the result), noise reduction, white balance and calibration, exposure and tone, texture, clarity and dehaze, masks (they add to the sliders for each pixel), tone curve, color mixer and point color, color grading, sharpening, lens blur, vignette and grain, then the color space of the result.

Sizes in the settings, such as the radius of sharpening, are in pixels of the original, so the engine scales them to the size of the result.
