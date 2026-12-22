# Deskflow

Deskflow is a free and open source keyboard and mouse sharing app. Use the keyboard, mouse, or trackpad of one computer to control nearby computers, and work seamlessly between them.

[Homepage](https://deskflow.org) [Code](https://github.com/deskflow/deskflo)

## Getting help online

 - View the [wiki](https://github.com/deskflow/deskflow/wiki) Online resource

### Chat with us
 - Main discussion on Matrix: [`#deskflow:matrix.org`](https://matrix.to/#/#deskflow:matrix.org) ([Matrix clients](https://matrix.org/ecosystem/clients/))
 - Discussion also happens on IRC: `#deskflow` or `#deskflow-dev` on [Libera Chat](https://libera.chat/)
 - Start a [new discussion](https://github.com/deskflow/deskflow/discussions) on our GitHub project.

## Reporting security issues

Check [Security](Security.md) to find out how to report security issues.

## Fork additions: wlr-protocol Wayland server backend

This fork (`FosterG4/deskflow`) adds a Wayland server backend for compositors without the
`xdg-desktop-portal` `InputCapture` portal (niri, sway, Hyprland, ...). It is selected
automatically on niri, or with `DESKFLOW_WAYLAND_BACKEND=wlr` (use `=portal` to force the
upstream portal path). The backend captures input through wlr-layer-shell barrier
strips, pointer lock and the relative-pointer protocol, injects input with the virtual
pointer/keyboard protocols, and shares the clipboard through `ext_data_control_v1`.

Global hotkeys and primary selection are not available with this backend; multi-output
layouts use the layout bounding box as the computer shape. See the repository README for
details, requirements and limitations.
