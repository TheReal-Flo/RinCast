#!/usr/bin/env python3
"""Write a Finder .DS_Store so a DMG opens with the classic drag-and-drop layout.

Used when Finder AppleScript is unavailable (headless CI). Icon positions are
in the same coordinate space Finder uses: RinCast.app on the left, Applications
on the right, branded background picture.
"""
from __future__ import annotations

import os
import sys

from ds_store import DSStore
from mac_alias import Alias


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: layout-dmg.py <mount-point>", file=sys.stderr)
        return 2
    mount = os.path.abspath(sys.argv[1])
    bg = os.path.join(mount, ".background", "background.png")
    store_path = os.path.join(mount, ".DS_Store")

    alias = Alias.for_file(bg)
    icvp = {
        "viewOptionsVersion": 1,
        "backgroundType": 2,
        "backgroundColorRed": 0.067,
        "backgroundColorGreen": 0.067,
        "backgroundColorBlue": 0.094,
        "backgroundImageAlias": alias.to_bytes(),
        "gridSpacing": 100.0,
        "arrangeBy": "none",
        "showIconPreview": True,
        "showItemInfo": False,
        "labelOnBottom": True,
        "textSize": 12.0,
        "iconSize": 128.0,
        "gridOffsetX": 0.0,
        "gridOffsetY": 0.0,
        "scrollPositionX": 0.0,
        "scrollPositionY": 0.0,
    }
    bwsp = {
        "ShowStatusBar": False,
        "WindowBounds": "{{180, 80}, {720, 460}}",
        "ContainerShowSidebar": False,
        "PreviewPaneVisibility": False,
        "SidebarWidth": 0,
        "ShowTabView": False,
        "ShowToolbar": False,
        "ShowPathbar": False,
        "ShowSidebar": False,
    }

    with DSStore.open(store_path, "w+") as d:
        d["."]["bwsp"] = bwsp
        d["."]["icvp"] = icvp
        d["."]["vstl"] = ("type", "icnv")
        d["RinCast.app"]["Iloc"] = (170, 230)
        d["Applications"]["Iloc"] = (550, 230)
        if os.path.exists(os.path.join(mount, "How to open RinCast.txt")):
            d["How to open RinCast.txt"]["Iloc"] = (360, 400)
    print("wrote", store_path)
    return 0


if __name__ == "__main__":
    sys.exit(main())
