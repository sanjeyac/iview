<p align="center"><img src="iview.png" width="128" alt="iview logo"></p>

# iview

A minimal image viewer in C and GTK 4, in the spirit of `feh`, with a thumbnail strip along the bottom, pan and zoom.

- One source file (`iview.c`), a binary of about 50 KB
- Only one dependency: `gtk4` (>= 4.12), which already pulls in gdk-pixbuf
- Thumbnails are decoded in the background and only when visible, so large folders stay fast
- Respects EXIF orientation

## Build

```sh
make
make install      # installs into ~/.local (override with PREFIX=/usr/local)
make uninstall
```

Requirements: a C compiler, `make`, `pkg-config` and the GTK 4 development files
(Arch: `gtk4`; Debian/Ubuntu: `libgtk-4-dev`; Fedora: `gtk4-devel`).

## Usage

```sh
iview photo.jpg      # opens the photo and lists the other images in its folder
iview some/folder/   # opens the first image of the folder
iview a.jpg b.png    # only the listed files
iview                # current directory
```

## Controls

| Action                  | Input                              |
|-------------------------|------------------------------------|
| Next image              | `→` `Space` `n`                    |
| Previous image          | `←` `Backspace` `p`                |
| First / last image      | `Home` / `End`                     |
| Zoom                    | mouse wheel, pinch, `+` `-`        |
| Fit to window           | `0`                                |
| Actual size (100%)      | `1`                                |
| Pan                     | drag, `h` `j` `k` `l`, `↑` `↓`     |
| Toggle thumbnail strip  | `t`                                |
| Grid view on / off      | `g`, or the dots button (top right) |
| Fullscreen              | `f` `F11`                          |
| Quit                    | `q` `Esc`                          |

### Grid view

Move the mouse to the top-right corner and a 3x3 dots button appears. Click it (or press `g`) to see every image of the folder at once.
Hover a thumbnail to see its file name, scroll or pinch to zoom, drag to pan, and click a thumbnail to open it.
`Esc`, `g` or `Enter` go back to the single image view. `+` `-` `0` and the arrow keys work here too.

Zoom is centered on the mouse pointer. Clicking a thumbnail opens it, and the mouse wheel over the strip scrolls it horizontally.

## Supported formats

Whatever your gdk-pixbuf installation can load (JPEG, PNG, GIF, WebP, BMP, TIFF, SVG, and more with extra loaders).

## Limitations

- Animated GIFs show only the first frame.
- No image editing and no slideshow mode.
