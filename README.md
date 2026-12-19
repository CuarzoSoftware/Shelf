# Shelf

<p align="left">
  <a href="https://github.com/CuarzoSoftware/Shelf/blob/main/LICENSE">
    <img src="https://img.shields.io/badge/license-LGPLv2.1-blue.svg" alt="Shelf is released under the LGPLv2.1 license." />
  </a>
</p>

> This project is part of the [Cuarzo Framework](https://cuarzosoftware.github.io/CuarzoSoftware/). Follow the instructions there to build and install it.

Dock for Cuarzo OS, built on Marco (Wayland layer shell).

Currently provides one auto-hiding dock per screen, styled after the macOS Monterey Dock.

## Editing apps

Right click an app in the dock and choose **Edit App…** to change its name, description, icon (a
theme icon name or a picture's path, or **Choose…** one among every installed icon, with a search
field), command, environment variables, the app id of its windows
and, with more than one graphics card, whether it uses the dedicated one. **Restore Original**
goes back to the installed entry.

The edits go to the app's own desktop entry in `~/.local/share/cuarzo/applications`
(`$XDG_DATA_HOME/cuarzo/applications`). Every Cuarzo app looks there before the other applications
folders, so the edited entry replaces the installed one in Cuarzo, and only in Cuarzo. Installed
entries are only copied there when you edit them. Pinning an app without an entry (e.g. run from a
terminal) makes one there, from its windows' app id and the command line of their process (asked to
Crystals), and a dropped `.desktop` file of an app that isn't installed is installed there.

Environment variables are set by the command (`env NAME=value … <command>`), so they don't reach
inside a Flatpak sandbox: use `flatpak run --env=NAME=value …` in the command for those.

## License

Released under the GNU Lesser General Public License v2.1. See [LICENSE](LICENSE).
