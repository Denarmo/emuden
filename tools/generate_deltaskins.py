#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
# SPDX-License-Identifier: GPL-3.0-or-later
"""Generates the bundled suite of 37 console-authentic .deltaskin archives in assets/skins/."""

from __future__ import annotations

import io
import json
import math
import os
import zipfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, List, Optional, Tuple

from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parent.parent
OUT_DIR = ROOT / "assets" / "skins"

# Portrait: 375x812 logical (rendered at 2x = 750x1624)
PW, PH = 375, 812
# Landscape: 812x375 logical (rendered at 2x = 1624x750)
LW, LH = 812, 375
SCALE = 2


def hex_rgba(hex_val: int, a: int = 255) -> Tuple[int, int, int, int]:
    return ((hex_val >> 16) & 0xFF, (hex_val >> 8) & 0xFF, hex_val & 0xFF, a)


def scale_rgb(c: Tuple[int, int, int, int], f: float, a: Optional[int] = None) -> Tuple[int, int, int, int]:
    return (
        max(0, min(255, int(c[0] * f))),
        max(0, min(255, int(c[1] * f))),
        max(0, min(255, int(c[2] * f))),
        c[3] if a is None else a,
    )


def lift_rgb(c: Tuple[int, int, int, int], delta: int, a: Optional[int] = None) -> Tuple[int, int, int, int]:
    return (
        max(0, min(255, c[0] + delta)),
        max(0, min(255, c[1] + delta)),
        max(0, min(255, c[2] + delta)),
        c[3] if a is None else a,
    )


def luma(c: Tuple[int, int, int, int]) -> float:
    return 0.299 * c[0] + 0.587 * c[1] + 0.114 * c[2]


def load_font(size: int, bold: bool = True) -> ImageFont.FreeTypeFont | ImageFont.ImageFont:
    candidates = []
    if bold:
        candidates += [
            ROOT / "assets" / "fonts" / "Inter-Bold.ttf",
            Path("C:/Windows/Fonts/segoeuib.ttf"),
            Path("C:/Windows/Fonts/arialbd.ttf"),
            Path("/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"),
        ]
    else:
        candidates += [
            ROOT / "assets" / "fonts" / "Inter-Regular.ttf",
            Path("C:/Windows/Fonts/segoeui.ttf"),
            Path("C:/Windows/Fonts/arial.ttf"),
            Path("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"),
        ]
    for p in candidates:
        if p.is_file():
            try:
                return ImageFont.truetype(str(p), size)
            except OSError:
                pass
    return ImageFont.load_default()


@dataclass
class Btn:
    input_name: str
    label: str
    fill: int
    ink: int
    zone: str  # "right" | "lsh" | "rsh" | "foot"
    rx: float
    ry: float
    w_scale: float = 1.0
    h_scale: float = 1.0
    shape: str = "circle"  # circle | pill | angled | bumper | square_framed | triangle
    glyph: str = ""  # ps_cross | ps_circle | ps_square | ps_triangle | up | down | left | right


@dataclass
class ConsoleDef:
    system_id: str
    skin_name: str
    badge: str
    game_type: str
    shell_bg: int
    bezel_bg: int
    trim: int
    dpad_fill: int = 0x262932
    stick_fill: int = 0x3A3F4B
    cstick_fill: int = 0xE8BA26
    accent: str = "none"  # none | gb_slots | ds_dots | woodgrain | metal | red_stripe | psp_ring | swirl
    power_led: bool = False
    dpad: str = "cross"  # none | cross | disc | split
    dpad_primary_left: bool = True
    right_dpad: bool = False
    right_dpad_kind: str = "cstick"  # cstick | ws_y
    left_stick: str = "none"  # none | round | concave | octagon | clicky | arcade_ball
    right_stick: str = "none"
    right_stick_rx: float = 0.24
    right_stick_ry: float = 0.78
    right_stick_scale: float = 0.80
    dual_screen: bool = False
    screen_aspect: float = 4.0 / 3.0
    buttons: List[Btn] = field(default_factory=list)


def diamond_buttons(
    cx: float,
    cy: float,
    dx: float,
    dy: float,
    labels: Tuple[str, str, str, str],  # left, bottom, top, right
    inputs: Tuple[str, str, str, str],
    fills: Tuple[int, int, int, int],
    ink: int,
    sc: float = 0.92,
) -> List[Btn]:
    return [
        Btn(inputs[0], labels[0], fills[0], ink, "right", cx - dx, cy, sc, sc),
        Btn(inputs[1], labels[1], fills[1], ink, "right", cx, cy + dy, sc, sc),
        Btn(inputs[2], labels[2], fills[2], ink, "right", cx, cy - dy, sc, sc),
        Btn(inputs[3], labels[3], fills[3], ink, "right", cx + dx, cy, sc, sc),
    ]


def ps_face(cx: float, cy: float, dx: float, dy: float, fill: int, sc: float = 0.92) -> List[Btn]:
    return [
        Btn("square", "", fill, 0xE27CC6, "right", cx - dx, cy, sc, sc, "circle", "ps_square"),
        Btn("cross", "", fill, 0x76A2F0, "right", cx, cy + dy, sc, sc, "circle", "ps_cross"),
        Btn("triangle", "", fill, 0x45CCA4, "right", cx, cy - dy, sc, sc, "circle", "ps_triangle"),
        Btn("circle", "", fill, 0xEE6464, "right", cx + dx, cy, sc, sc, "circle", "ps_circle"),
    ]


def sega_six() -> List[Btn]:
    return [
        Btn("x", "X", 0x2F323A, 0xD8DCE4, "right", 0.22, 0.29, 0.78, 0.78),
        Btn("y", "Y", 0x2F323A, 0xD8DCE4, "right", 0.50, 0.22, 0.78, 0.78),
        Btn("z", "Z", 0x2F323A, 0xD8DCE4, "right", 0.78, 0.29, 0.78, 0.78),
        Btn("a", "A", 0x22252C, 0xF0F2F6, "right", 0.20, 0.66, 0.92, 0.92),
        Btn("b", "B", 0x22252C, 0xF0F2F6, "right", 0.48, 0.59, 0.92, 0.92),
        Btn("c", "C", 0x22252C, 0xF0F2F6, "right", 0.76, 0.66, 0.92, 0.92),
    ]


def build_catalog() -> List[ConsoleDef]:
    d = "com.rileytestut.delta.game."
    e = "io.github.denarmo.emuden.game."
    return [
        # Nintendo
        ConsoleDef(
            "gb", "EmuDEN DMG-01", "GAME BOY", e + "gb",
            0xC8C4B8, 0x5B605A, 0x8D3B62, 0x25272B, accent="gb_slots", power_led=True, screen_aspect=10 / 9,
            buttons=[
                Btn("b", "B", 0x9B245B, 0xF7EFF4, "right", 0.34, 0.58, 1.06, 1.06),
                Btn("a", "A", 0x9B245B, 0xF7EFF4, "right", 0.72, 0.38, 1.06, 1.06),
                Btn("select", "SELECT", 0x797C82, 0xF4F4F6, "foot", 0.36, 0.5, 1.08, 0.50, "angled"),
                Btn("start", "START", 0x797C82, 0xF4F4F6, "foot", 0.64, 0.5, 1.08, 0.50, "angled"),
            ],
        ),
        ConsoleDef(
            "gbc", "EmuDEN Grape Color", "GAME BOY COLOR", d + "gbc",
            0x5A3E9E, 0x1E2028, 0x3D2970, 0x23252B, accent="gb_slots", power_led=True, screen_aspect=10 / 9,
            buttons=[
                Btn("b", "B", 0x24262C, 0xE6E7EE, "right", 0.34, 0.58, 1.06, 1.06),
                Btn("a", "A", 0x24262C, 0xE6E7EE, "right", 0.72, 0.38, 1.06, 1.06),
                Btn("select", "SELECT", 0x332B52, 0xDCDDE8, "foot", 0.36, 0.5, 1.05, 0.50, "pill"),
                Btn("start", "START", 0x332B52, 0xDCDDE8, "foot", 0.64, 0.5, 1.05, 0.50, "pill"),
            ],
        ),
        ConsoleDef(
            "gba", "EmuDEN Indigo Advance", "GAME BOY ADVANCE", d + "gba",
            0x493E9C, 0x1D1F26, 0x342B78, 0xBEC3CC, accent="ds_dots", power_led=True, screen_aspect=3 / 2,
            buttons=[
                Btn("l", "L", 0xB8BEC8, 0x232732, "lsh", 0.5, 0.5, 1.5, 0.72, "bumper"),
                Btn("r", "R", 0xB8BEC8, 0x232732, "rsh", 0.5, 0.5, 1.5, 0.72, "bumper"),
                Btn("b", "B", 0xC2C7D0, 0x262936, "right", 0.34, 0.58, 1.06, 1.06),
                Btn("a", "A", 0xC2C7D0, 0x262936, "right", 0.72, 0.38, 1.06, 1.06),
                Btn("select", "SELECT", 0x99A0AC, 0x1E2028, "foot", 0.36, 0.5, 1.0, 0.48, "pill"),
                Btn("start", "START", 0x99A0AC, 0x1E2028, "foot", 0.64, 0.5, 1.0, 0.48, "pill"),
            ],
        ),
        ConsoleDef(
            "nds", "EmuDEN Dual Lite", "NINTENDO DS", d + "ds",
            0xECEFF4, 0x20232B, 0xC6CCD6, 0xD2D7E0, accent="ds_dots", power_led=True,
            dual_screen=True, screen_aspect=4 / 3,
            buttons=[
                Btn("l", "L", 0xD2D7E0, 0x222630, "lsh", 0.5, 0.5, 1.45, 0.70, "bumper"),
                Btn("r", "R", 0xD2D7E0, 0x222630, "rsh", 0.5, 0.5, 1.45, 0.70, "bumper"),
                *diamond_buttons(0.52, 0.49, 0.22, 0.24, ("Y", "B", "X", "A"), ("y", "b", "x", "a"),
                                 (0xDDE1EA, 0xDDE1EA, 0xDDE1EA, 0xDDE1EA), 0x2A303C, 0.90),
                Btn("select", "SELECT", 0xC8CED8, 0x2A303C, "foot", 0.36, 0.5, 1.0, 0.48, "pill"),
                Btn("start", "START", 0xC8CED8, 0x2A303C, "foot", 0.64, 0.5, 1.0, 0.48, "pill"),
            ],
        ),
        ConsoleDef(
            "3ds", "EmuDEN New 3DS Matte", "NINTENDO 3DS", e + "3ds",
            0x1E2128, 0x111317, 0x323742, 0x343844, 0x888E99, 0x6D727D,
            accent="ds_dots", power_led=True, dpad_primary_left=False,
            left_stick="concave", right_stick="round", right_stick_rx=0.17, right_stick_ry=0.22,
            right_stick_scale=0.50, dual_screen=True, screen_aspect=5 / 3,
            buttons=[
                Btn("l", "L", 0x353944, 0xEDEFF4, "lsh", 0.28, 0.5, 1.15, 0.68, "bumper"),
                Btn("zl", "ZL", 0x454B5A, 0xEDEFF4, "lsh", 0.72, 0.5, 1.08, 0.64, "bumper"),
                Btn("r", "R", 0x353944, 0xEDEFF4, "rsh", 0.72, 0.5, 1.15, 0.68, "bumper"),
                Btn("zr", "ZR", 0x454B5A, 0xEDEFF4, "rsh", 0.28, 0.5, 1.08, 0.64, "bumper"),
                *diamond_buttons(0.60, 0.56, 0.21, 0.23, ("Y", "B", "X", "A"), ("y", "b", "x", "a"),
                                 (0x3BA65A, 0xE2B62E, 0x3878D8, 0xDC4842), 0xFFFFFF, 0.86),
                Btn("select", "SELECT", 0x2F3440, 0xE2E6F0, "foot", 0.27, 0.5, 0.90, 0.48, "pill"),
                Btn("home", "HOME", 0x383E4C, 0xFFFFFF, "foot", 0.50, 0.5, 0.86, 0.48, "pill"),
                Btn("start", "START", 0x2F3440, 0xE2E6F0, "foot", 0.73, 0.5, 0.90, 0.48, "pill"),
            ],
        ),
        ConsoleDef(
            "pokemini", "EmuDEN Pocket Mini", "POKEMON MINI", e + "pokemini",
            0x287EA8, 0x1E2630, 0xF0A824, 0x232B36, screen_aspect=3 / 2,
            buttons=[
                Btn("shake", "SHAKE", 0xD98E24, 0x1E1A12, "lsh", 0.5, 0.5, 1.45, 0.70, "bumper"),
                Btn("c", "C", 0xF0AC28, 0x1E1A12, "rsh", 0.5, 0.5, 1.45, 0.70, "bumper"),
                Btn("b", "B", 0xEAEFF4, 0x1F2732, "right", 0.34, 0.58, 1.04, 1.04),
                Btn("a", "A", 0xEAEFF4, 0x1F2732, "right", 0.72, 0.38, 1.04, 1.04),
                Btn("power", "PWR", 0x205A78, 0xF0F4F8, "foot", 0.50, 0.5, 1.05, 0.48, "pill"),
            ],
        ),
        ConsoleDef(
            "nes", "EmuDEN NES Classic", "NINTENDO", d + "nes",
            0xCFCFC8, 0x212226, 0x2A2C32, 0x1D1E22,
            buttons=[
                Btn("b", "B", 0xD92B28, 0xFFFFFF, "right", 0.33, 0.52, 1.04, 1.04, "square_framed"),
                Btn("a", "A", 0xD92B28, 0xFFFFFF, "right", 0.71, 0.52, 1.04, 1.04, "square_framed"),
                Btn("select", "SELECT", 0x2A2B30, 0xEAEAE6, "foot", 0.36, 0.5, 1.08, 0.48, "pill"),
                Btn("start", "START", 0x2A2B30, 0xEAEAE6, "foot", 0.64, 0.5, 1.08, 0.48, "pill"),
            ],
        ),
        ConsoleDef(
            "snes", "EmuDEN Super Classic", "SUPER NINTENDO", d + "snes",
            0xC8C6CE, 0x22232A, 0x7C7A86, 0x4E4F58,
            buttons=[
                Btn("l", "L", 0xA8A6B2, 0x23242C, "lsh", 0.5, 0.5, 1.5, 0.72, "bumper"),
                Btn("r", "R", 0xA8A6B2, 0x23242C, "rsh", 0.5, 0.5, 1.5, 0.72, "bumper"),
                *diamond_buttons(0.52, 0.49, 0.22, 0.24, ("Y", "B", "X", "A"), ("y", "b", "x", "a"),
                                 (0x9C8ECE, 0x5E45A0, 0x9C8ECE, 0x5E45A0), 0xFFFFFF, 0.92),
                Btn("select", "SELECT", 0x5A5B64, 0xF0EFF6, "foot", 0.36, 0.5, 1.08, 0.48, "angled"),
                Btn("start", "START", 0x5A5B64, 0xF0EFF6, "foot", 0.64, 0.5, 1.08, 0.48, "angled"),
            ],
        ),
        ConsoleDef(
            "virtualboy", "EmuDEN Crimson Visor", "VIRTUAL BOY", e + "virtualboy",
            0x181316, 0x120406, 0xD82828, 0x2E2428, right_dpad=True, right_dpad_kind="cstick",
            screen_aspect=16 / 9,
            buttons=[
                Btn("l", "L", 0x382026, 0xFFD0D0, "lsh", 0.5, 0.5, 1.45, 0.70, "bumper"),
                Btn("r", "R", 0x382026, 0xFFD0D0, "rsh", 0.5, 0.5, 1.45, 0.70, "bumper"),
                Btn("b", "B", 0xC82424, 0xFFFFFF, "right", 0.68, 0.84, 0.84, 0.84),
                Btn("a", "A", 0xD82C2C, 0xFFFFFF, "right", 0.88, 0.62, 0.84, 0.84),
                Btn("select", "SELECT", 0x3A2026, 0xFFD6D6, "foot", 0.36, 0.5, 1.05, 0.48, "pill"),
                Btn("start", "START", 0x3A2026, 0xFFD6D6, "foot", 0.64, 0.5, 1.05, 0.48, "pill"),
            ],
        ),
        ConsoleDef(
            "n64", "EmuDEN Trident 64", "NINTENDO 64", d + "n64",
            0x292B32, 0x13151A, 0x464B58, 0x464A54, 0xC2C6CE,
            dpad_primary_left=False, left_stick="octagon",
            buttons=[
                Btn("l", "L", 0x4E5360, 0xF2F4F8, "lsh", 0.28, 0.5, 1.12, 0.68, "bumper"),
                Btn("z", "Z", 0x626878, 0xFFFFFF, "lsh", 0.72, 0.5, 1.12, 0.68, "bumper"),
                Btn("r", "R", 0x4E5360, 0xF2F4F8, "rsh", 0.5, 0.5, 1.45, 0.70, "bumper"),
                Btn("b", "B", 0x269E4A, 0xFFFFFF, "right", 0.22, 0.55, 0.90, 0.90),
                Btn("a", "A", 0x2868D8, 0xFFFFFF, "right", 0.36, 0.79, 1.02, 1.02),
                Btn("cUp", "", 0xE6B824, 0x241B04, "right", 0.72, 0.17, 0.72, 0.72, "circle", "up"),
                Btn("cDown", "", 0xE6B824, 0x241B04, "right", 0.72, 0.49, 0.72, 0.72, "circle", "down"),
                Btn("cLeft", "", 0xE6B824, 0x241B04, "right", 0.54, 0.33, 0.72, 0.72, "circle", "left"),
                Btn("cRight", "", 0xE6B824, 0x241B04, "right", 0.90, 0.33, 0.72, 0.72, "circle", "right"),
                Btn("start", "START", 0xD82C28, 0xFFFFFF, "foot", 0.50, 0.5, 0.95, 0.56, "pill"),
            ],
        ),
        ConsoleDef(
            "gamecube", "EmuDEN Indigo Cube", "GAMECUBE", e + "gamecube",
            0x4E429E, 0x18152C, 0x6D62BA, 0xC2C6CE, 0xC8CCD4, 0xE8BA26,
            dpad_primary_left=False, left_stick="octagon", right_stick="octagon",
            right_stick_rx=0.24, right_stick_ry=0.77, right_stick_scale=0.76,
            buttons=[
                Btn("l", "L", 0xB8BCC6, 0x222038, "lsh", 0.5, 0.5, 1.45, 0.70, "bumper"),
                Btn("z", "Z", 0x6A5EC8, 0xFFFFFF, "rsh", 0.28, 0.5, 1.04, 0.64, "bumper"),
                Btn("r", "R", 0xB8BCC6, 0x222038, "rsh", 0.72, 0.5, 1.22, 0.68, "bumper"),
                Btn("a", "A", 0x24A860, 0xFFFFFF, "right", 0.60, 0.44, 1.12, 1.12),
                Btn("b", "B", 0xDA3434, 0xFFFFFF, "right", 0.33, 0.50, 0.78, 0.78),
                Btn("y", "Y", 0xC2C6D0, 0x222434, "right", 0.58, 0.16, 0.88, 0.68, "pill"),
                Btn("x", "X", 0xC2C6D0, 0x222434, "right", 0.87, 0.42, 0.68, 0.88, "pill"),
                Btn("start", "START", 0xC2C6D0, 0x222434, "foot", 0.50, 0.5, 0.90, 0.48, "pill"),
            ],
        ),
        ConsoleDef(
            "wii", "EmuDEN Motion White", "WII", e + "wii",
            0xEDEFF4, 0x1D2026, 0x4AA6EA, 0xD8DCE4, 0xF6F8FC,
            dpad_primary_left=False, left_stick="octagon", screen_aspect=16 / 9,
            buttons=[
                Btn("c", "C", 0xD8DCE4, 0x252A34, "lsh", 0.28, 0.5, 1.05, 0.66, "bumper"),
                Btn("z", "Z", 0xCBD0DA, 0x252A34, "lsh", 0.72, 0.5, 1.12, 0.68, "bumper"),
                Btn("shake", "SHAKE", 0x4AA6EA, 0xFFFFFF, "rsh", 0.5, 0.5, 1.55, 0.70, "bumper"),
                Btn("a", "A", 0xFFFFFF, 0x222834, "right", 0.44, 0.34, 1.10, 1.10),
                Btn("b", "B", 0xDCE0E8, 0x222834, "right", 0.78, 0.38, 0.90, 0.90),
                Btn("1", "1", 0xD8DCE4, 0x222834, "right", 0.34, 0.74, 0.82, 0.82),
                Btn("2", "2", 0xD8DCE4, 0x222834, "right", 0.66, 0.74, 0.82, 0.82),
                Btn("minus", "-", 0xCBD0DA, 0x222834, "foot", 0.36, 0.5, 0.88, 0.48, "pill"),
                Btn("plus", "+", 0xCBD0DA, 0x222834, "foot", 0.64, 0.5, 0.88, 0.48, "pill"),
            ],
        ),
        # Sega & Sony
        ConsoleDef(
            "sg1000", "EmuDEN SG-1000", "SG-1000", e + "sg1000",
            0x1B1D22, 0x121418, 0xDC3028, 0x2F323B, accent="red_stripe", dpad="disc",
            buttons=[
                Btn("1", "1", 0x2D303A, 0xF4F6FA, "right", 0.34, 0.58, 1.06, 1.06),
                Btn("2", "2", 0x2D303A, 0xF4F6FA, "right", 0.72, 0.40, 1.06, 1.06),
                Btn("pause", "PAUSE", 0xDC3028, 0xFFFFFF, "foot", 0.50, 0.5, 1.15, 0.50, "pill"),
            ],
        ),
        ConsoleDef(
            "sms", "EmuDEN Master System", "MASTER SYSTEM", e + "sms",
            0x1B1D22, 0x121418, 0xDC3028, 0x2F323B, accent="red_stripe", dpad="disc",
            buttons=[
                Btn("1", "1", 0x2D303A, 0xF4F6FA, "right", 0.34, 0.58, 1.06, 1.06),
                Btn("2", "2", 0x2D303A, 0xF4F6FA, "right", 0.72, 0.40, 1.06, 1.06),
                Btn("pause", "PAUSE", 0xDC3028, 0xFFFFFF, "foot", 0.50, 0.5, 1.15, 0.50, "pill"),
            ],
        ),
        ConsoleDef(
            "gg", "EmuDEN Game Gear", "GAME GEAR", e + "gg",
            0x252830, 0x14161C, 0x2D64DC, 0x363A46, accent="ds_dots", power_led=True, dpad="disc",
            screen_aspect=10 / 9,
            buttons=[
                Btn("1", "1", 0x353946, 0xF2F4F8, "right", 0.34, 0.58, 1.06, 1.06),
                Btn("2", "2", 0x353946, 0xF2F4F8, "right", 0.72, 0.40, 1.06, 1.06),
                Btn("start", "START", 0x2D64DC, 0xFFFFFF, "foot", 0.50, 0.5, 1.18, 0.50, "pill"),
            ],
        ),
        ConsoleDef(
            "genesis", "EmuDEN Mega Drive 6", "MEGA DRIVE", d + "genesis",
            0x16181E, 0x0E1014, 0xD83228, 0x2C303A, dpad="disc",
            buttons=[
                *sega_six(),
                Btn("mode", "MODE", 0x323642, 0xE6E8EE, "foot", 0.35, 0.5, 1.0, 0.48, "pill"),
                Btn("start", "START", 0x3A3F4E, 0xFFFFFF, "foot", 0.65, 0.5, 1.12, 0.50, "pill"),
            ],
        ),
        ConsoleDef(
            "32x", "EmuDEN Super 32X", "SEGA 32X", e + "32x",
            0x16181E, 0x0E1014, 0xE2B424, 0x2C303A, dpad="disc",
            buttons=[
                *sega_six(),
                Btn("mode", "MODE", 0x323642, 0xE6E8EE, "foot", 0.35, 0.5, 1.0, 0.48, "pill"),
                Btn("start", "START", 0x3A3F4E, 0xFFFFFF, "foot", 0.65, 0.5, 1.12, 0.50, "pill"),
            ],
        ),
        ConsoleDef(
            "saturn", "EmuDEN Saturn Pad", "SEGA SATURN", e + "saturn",
            0x1E2128, 0x111318, 0x4678C8, 0x323642, dpad="disc",
            buttons=[
                Btn("l", "L", 0x323642, 0xECEFF6, "lsh", 0.5, 0.5, 1.45, 0.70, "bumper"),
                Btn("r", "R", 0x323642, 0xECEFF6, "rsh", 0.5, 0.5, 1.45, 0.70, "bumper"),
                *sega_six(),
                Btn("start", "START", 0x353A48, 0xFFFFFF, "foot", 0.50, 0.5, 1.15, 0.50, "pill"),
            ],
        ),
        ConsoleDef(
            "dreamcast", "EmuDEN Dream Swirl", "DREAMCAST", e + "dreamcast",
            0xE6E8EE, 0x1C2028, 0x2F6FD8, 0xCDD2DC, 0xD4D9E2,
            accent="swirl", dpad_primary_left=False, left_stick="round",
            buttons=[
                Btn("l", "L", 0xCFD4DF, 0x222632, "lsh", 0.5, 0.5, 1.45, 0.70, "bumper"),
                Btn("r", "R", 0xCFD4DF, 0x222632, "rsh", 0.5, 0.5, 1.45, 0.70, "bumper"),
                *diamond_buttons(0.52, 0.49, 0.22, 0.24, ("X", "A", "Y", "B"), ("x", "a", "y", "b"),
                                 (0x3276DC, 0x2DA458, 0xE2B624, 0xDA3838), 0xFFFFFF, 0.92),
                Btn("start", "START", 0xCBD0DC, 0x222632, "foot", 0.50, 0.5, 1.0, 0.52, "triangle"),
            ],
        ),
        ConsoleDef(
            "psx", "EmuDEN PS Classic Grey", "PLAYSTATION", e + "psx",
            0xA6A9B0, 0x1D1F24, 0x6D717C, 0x4B4E56, dpad="split",
            buttons=[
                Btn("l2", "L2", 0x626670, 0xFFFFFF, "lsh", 0.28, 0.5, 1.10, 0.66, "bumper"),
                Btn("l1", "L1", 0x767A86, 0xFFFFFF, "lsh", 0.72, 0.5, 1.14, 0.68, "bumper"),
                Btn("r1", "R1", 0x767A86, 0xFFFFFF, "rsh", 0.28, 0.5, 1.14, 0.68, "bumper"),
                Btn("r2", "R2", 0x626670, 0xFFFFFF, "rsh", 0.72, 0.5, 1.10, 0.66, "bumper"),
                *ps_face(0.52, 0.49, 0.22, 0.24, 0x3B3E46, 0.92),
                Btn("select", "SELECT", 0x6A6E78, 0xFFFFFF, "foot", 0.36, 0.5, 1.0, 0.46, "pill"),
                Btn("start", "START", 0x6A6E78, 0xFFFFFF, "foot", 0.64, 0.5, 1.0, 0.50, "triangle"),
            ],
        ),
        ConsoleDef(
            "ps2", "EmuDEN Obsidian DualShock", "PLAYSTATION 2", e + "ps2",
            0x16181E, 0x0D0E12, 0x3664C8, 0x2D313B, 0x2B2E36, 0x2B2E36,
            dpad="split", dpad_primary_left=True, left_stick="round", right_stick="round",
            right_stick_rx=0.24, right_stick_ry=0.78, right_stick_scale=0.78,
            buttons=[
                Btn("l2", "L2", 0x2A2E38, 0xEAECEF, "lsh", 0.28, 0.5, 1.10, 0.66, "bumper"),
                Btn("l1", "L1", 0x353A46, 0xFFFFFF, "lsh", 0.72, 0.5, 1.14, 0.68, "bumper"),
                Btn("r1", "R1", 0x353A46, 0xFFFFFF, "rsh", 0.28, 0.5, 1.14, 0.68, "bumper"),
                Btn("r2", "R2", 0x2A2E38, 0xEAECEF, "rsh", 0.72, 0.5, 1.10, 0.66, "bumper"),
                *ps_face(0.62, 0.36, 0.19, 0.21, 0x242830, 0.84),
                Btn("select", "SELECT", 0x2E323C, 0xE2E6F0, "foot", 0.36, 0.5, 1.0, 0.46, "pill"),
                Btn("start", "START", 0x2E323C, 0xE2E6F0, "foot", 0.64, 0.5, 1.0, 0.50, "triangle"),
            ],
        ),
        ConsoleDef(
            "psp", "EmuDEN Piano Portable", "PSP", e + "psp",
            0x16181D, 0x0B0C0F, 0xB8BDC8, 0x2D313B, 0x2F333D,
            accent="psp_ring", power_led=True, dpad="split", dpad_primary_left=True,
            left_stick="concave", screen_aspect=16 / 9,
            buttons=[
                Btn("l", "L", 0x2C303A, 0xF0F2F6, "lsh", 0.5, 0.5, 1.45, 0.70, "bumper"),
                Btn("r", "R", 0x2C303A, 0xF0F2F6, "rsh", 0.5, 0.5, 1.45, 0.70, "bumper"),
                *ps_face(0.52, 0.49, 0.22, 0.24, 0x252830, 0.90),
                Btn("select", "SELECT", 0x2B2F39, 0xE4E7F0, "foot", 0.36, 0.5, 1.04, 0.46, "pill"),
                Btn("start", "START", 0x2B2F39, 0xE4E7F0, "foot", 0.64, 0.5, 1.04, 0.46, "pill"),
            ],
        ),
        # NEC, SNK, Bandai, Atari, Arcade, PICO-8, Universal
        ConsoleDef(
            "pce", "EmuDEN PC Engine", "PC ENGINE", e + "pce",
            0xE8E5DC, 0x222328, 0xD84228, 0x282A30,
            buttons=[
                Btn("iii", "III", 0xC6C2B8, 0x24262C, "right", 0.22, 0.26, 0.72, 0.72),
                Btn("iv", "IV", 0xC6C2B8, 0x24262C, "right", 0.51, 0.22, 0.72, 0.72),
                Btn("vi", "VI", 0xC6C2B8, 0x24262C, "right", 0.80, 0.26, 0.72, 0.72),
                Btn("ii", "II", 0xD84228, 0xFFFFFF, "right", 0.34, 0.67, 1.04, 1.04),
                Btn("i", "I", 0xD84228, 0xFFFFFF, "right", 0.72, 0.54, 1.04, 1.04),
                Btn("select", "SELECT", 0x52555E, 0xFFFFFF, "foot", 0.36, 0.5, 1.08, 0.48, "pill"),
                Btn("run", "RUN", 0x52555E, 0xFFFFFF, "foot", 0.64, 0.5, 1.08, 0.48, "pill"),
            ],
        ),
        ConsoleDef(
            "ngp", "EmuDEN Neo Pocket", "NEO GEO POCKET", e + "ngp",
            0x242830, 0x161820, 0xD83A32, stick_fill=0x1D2028, power_led=True,
            dpad="none", left_stick="clicky", screen_aspect=10 / 9,
            buttons=[
                Btn("b", "B", 0x1D2028, 0xF0F2F6, "right", 0.34, 0.58, 1.06, 1.06),
                Btn("a", "A", 0x1D2028, 0xF0F2F6, "right", 0.72, 0.38, 1.06, 1.06),
                Btn("option", "OPTION", 0x3D4250, 0xFFFFFF, "foot", 0.50, 0.5, 1.18, 0.50, "pill"),
            ],
        ),
        ConsoleDef(
            "ngpc", "EmuDEN Neo Pocket Color", "NEO GEO POCKET COLOR", e + "ngpc",
            0x263A6C, 0x161820, 0xD83A32, stick_fill=0x1D2028, power_led=True,
            dpad="none", left_stick="clicky", screen_aspect=10 / 9,
            buttons=[
                Btn("b", "B", 0x1D2028, 0xF0F2F6, "right", 0.34, 0.58, 1.06, 1.06),
                Btn("a", "A", 0x1D2028, 0xF0F2F6, "right", 0.72, 0.38, 1.06, 1.06),
                Btn("option", "OPTION", 0x3D4250, 0xFFFFFF, "foot", 0.50, 0.5, 1.18, 0.50, "pill"),
            ],
        ),
        ConsoleDef(
            "wonderswan", "EmuDEN WonderSwan Silver", "WONDERSWAN", e + "wonderswan",
            0xC8CED8, 0x1D222C, 0x526480, 0x2E3440, right_dpad=True, right_dpad_kind="ws_y",
            screen_aspect=14 / 9,
            buttons=[
                Btn("b", "B", 0x4A5260, 0xFFFFFF, "right", 0.66, 0.84, 0.86, 0.86),
                Btn("a", "A", 0x4A5260, 0xFFFFFF, "right", 0.88, 0.64, 0.86, 0.86),
                Btn("rotate", "ROTATE", 0x3E4654, 0xFFFFFF, "foot", 0.36, 0.5, 1.06, 0.48, "pill"),
                Btn("start", "START", 0x3E4654, 0xFFFFFF, "foot", 0.64, 0.5, 1.06, 0.48, "pill"),
            ],
        ),
        ConsoleDef(
            "wsc", "EmuDEN WonderSwan Color", "WONDERSWAN COLOR", e + "wsc",
            0x30589E, 0x1D222C, 0x526480, 0x2E3440, right_dpad=True, right_dpad_kind="ws_y",
            screen_aspect=14 / 9,
            buttons=[
                Btn("b", "B", 0x223868, 0xFFFFFF, "right", 0.66, 0.84, 0.86, 0.86),
                Btn("a", "A", 0x223868, 0xFFFFFF, "right", 0.88, 0.64, 0.86, 0.86),
                Btn("rotate", "ROTATE", 0x3E4654, 0xFFFFFF, "foot", 0.36, 0.5, 1.06, 0.48, "pill"),
                Btn("start", "START", 0x3E4654, 0xFFFFFF, "foot", 0.64, 0.5, 1.06, 0.48, "pill"),
            ],
        ),
        ConsoleDef(
            "atari2600", "EmuDEN Woody 2600", "ATARI 2600", e + "atari2600",
            0x1B1918, 0x12100F, 0x704324, stick_fill=0x2E2C2A, accent="woodgrain",
            dpad="none", left_stick="clicky",
            buttons=[
                Btn("fire", "FIRE", 0xDA3228, 0xFFFFFF, "right", 0.54, 0.49, 1.30, 1.30),
                Btn("diff_l", "DIF L", 0x4A443E, 0xEDEAE4, "foot", 0.22, 0.5, 0.90, 0.48, "pill"),
                Btn("select", "SELECT", 0x625B54, 0xFFFFFF, "foot", 0.49, 0.5, 0.95, 0.48, "pill"),
                Btn("reset", "RESET", 0x625B54, 0xFFFFFF, "foot", 0.76, 0.5, 0.95, 0.48, "pill"),
            ],
        ),
        ConsoleDef(
            "atari5200", "EmuDEN SuperSystem 5200", "ATARI 5200", e + "atari5200",
            0x202226, 0x131518, 0x888E98, stick_fill=0x32363E, accent="metal",
            dpad="none", left_stick="round",
            buttons=[
                Btn("fire1", "F1", 0xD8322C, 0xFFFFFF, "right", 0.34, 0.58, 1.04, 1.04),
                Btn("fire2", "F2", 0xD8322C, 0xFFFFFF, "right", 0.72, 0.38, 1.04, 1.04),
                Btn("pause", "PAUSE", 0x464B56, 0xF0F2F6, "foot", 0.36, 0.5, 1.05, 0.48, "pill"),
                Btn("start", "START", 0x464B56, 0xF0F2F6, "foot", 0.64, 0.5, 1.05, 0.48, "pill"),
            ],
        ),
        ConsoleDef(
            "atari7800", "EmuDEN ProSystem 7800", "ATARI 7800", e + "atari7800",
            0x1D1F24, 0x121317, 0x989EA8, 0x30343C, accent="metal",
            buttons=[
                Btn("1", "1", 0xD8342E, 0xFFFFFF, "right", 0.34, 0.58, 1.05, 1.05),
                Btn("2", "2", 0xD8342E, 0xFFFFFF, "right", 0.72, 0.39, 1.05, 1.05),
                Btn("select", "SELECT", 0x4E535E, 0xFFFFFF, "foot", 0.26, 0.5, 0.90, 0.48, "pill"),
                Btn("pause", "PAUSE", 0x4E535E, 0xFFFFFF, "foot", 0.51, 0.5, 0.90, 0.48, "pill"),
                Btn("reset", "RESET", 0x4E535E, 0xFFFFFF, "foot", 0.76, 0.5, 0.90, 0.48, "pill"),
            ],
        ),
        ConsoleDef(
            "lynx", "EmuDEN Lynx Slate", "ATARI LYNX", e + "lynx",
            0x2C3038, 0x181A1F, 0x6E7482, 0x3D424D, power_led=True, screen_aspect=160 / 102,
            buttons=[
                Btn("b", "B", 0x454B58, 0xFFFFFF, "right", 0.34, 0.58, 1.05, 1.05),
                Btn("a", "A", 0x454B58, 0xFFFFFF, "right", 0.72, 0.38, 1.05, 1.05),
                Btn("opt1", "OPT 1", 0x4D5360, 0xF0F2F6, "foot", 0.26, 0.5, 0.90, 0.48, "pill"),
                Btn("pause", "PAUSE", 0xD84830, 0xFFFFFF, "foot", 0.51, 0.5, 0.94, 0.48, "pill"),
                Btn("opt2", "OPT 2", 0x4D5360, 0xF0F2F6, "foot", 0.76, 0.5, 0.90, 0.48, "pill"),
            ],
        ),
        ConsoleDef(
            "jaguar", "EmuDEN Jaguar 64", "ATARI JAGUAR", e + "jaguar",
            0x212328, 0x131518, 0xDC302C, 0x343842,
            buttons=[
                Btn("a", "A", 0xD6302E, 0xFFFFFF, "right", 0.20, 0.62, 0.90, 0.90),
                Btn("b", "B", 0xD6302E, 0xFFFFFF, "right", 0.50, 0.48, 0.90, 0.90),
                Btn("c", "C", 0xD6302E, 0xFFFFFF, "right", 0.80, 0.34, 0.90, 0.90),
                Btn("pause", "PAUSE", 0xD6302E, 0xFFFFFF, "foot", 0.36, 0.5, 1.05, 0.48, "pill"),
                Btn("option", "OPTION", 0x424752, 0xFFFFFF, "foot", 0.64, 0.5, 1.05, 0.48, "pill"),
            ],
        ),
        ConsoleDef(
            "vectrex", "EmuDEN Vector Glow", "VECTREX", e + "vectrex",
            0x12151B, 0x090B0E, 0x6ED4FF, stick_fill=0x252B36,
            dpad="none", left_stick="round", screen_aspect=3 / 4,
            buttons=[
                Btn("1", "1", 0x263244, 0x9EE8FF, "right", 0.16, 0.55, 0.76, 0.76),
                Btn("2", "2", 0x263244, 0x9EE8FF, "right", 0.39, 0.49, 0.76, 0.76),
                Btn("3", "3", 0x263244, 0x9EE8FF, "right", 0.62, 0.43, 0.76, 0.76),
                Btn("4", "4", 0x263244, 0x9EE8FF, "right", 0.85, 0.37, 0.76, 0.76),
                Btn("select", "SELECT", 0x232A36, 0xD2EEFF, "foot", 0.36, 0.5, 1.04, 0.48, "pill"),
                Btn("start", "START", 0x232A36, 0xD2EEFF, "foot", 0.64, 0.5, 1.04, 0.48, "pill"),
            ],
        ),
        ConsoleDef(
            "msx", "EmuDEN MSX Deck", "MSX", e + "msx",
            0x1D232E, 0x11151C, 0x528CE0, 0x31394A,
            buttons=[
                Btn("b", "A", 0x364258, 0xF2F5FA, "right", 0.34, 0.58, 1.04, 1.04),
                Btn("a", "B", 0x364258, 0xF2F5FA, "right", 0.72, 0.38, 1.04, 1.04),
                Btn("select", "SELECT", 0x31394A, 0xE6EBF5, "foot", 0.36, 0.5, 1.05, 0.48, "pill"),
                Btn("start", "START", 0x31394A, 0xE6EBF5, "foot", 0.64, 0.5, 1.05, 0.48, "pill"),
            ],
        ),
        ConsoleDef(
            "arcade", "EmuDEN Candy Cab", "ARCADE", e + "arcade",
            0x232730, 0x121419, 0xE24038, stick_fill=0xE23C34, accent="metal",
            dpad="none", left_stick="arcade_ball",
            buttons=[
                Btn("1", "1", 0xE24038, 0xFFFFFF, "right", 0.22, 0.30, 0.82, 0.82),
                Btn("2", "2", 0xE8B828, 0x201804, "right", 0.50, 0.24, 0.82, 0.82),
                Btn("3", "3", 0x3680DC, 0xFFFFFF, "right", 0.78, 0.30, 0.82, 0.82),
                Btn("4", "4", 0xE24038, 0xFFFFFF, "right", 0.20, 0.67, 0.88, 0.88),
                Btn("5", "5", 0xE8B828, 0x201804, "right", 0.48, 0.62, 0.88, 0.88),
                Btn("6", "6", 0x3680DC, 0xFFFFFF, "right", 0.76, 0.67, 0.88, 0.88),
                Btn("coin", "COIN", 0x4A4E5A, 0xFFFFFF, "foot", 0.36, 0.5, 1.04, 0.48, "pill"),
                Btn("start", "1P", 0xF0F2F6, 0x1E2028, "foot", 0.64, 0.5, 1.04, 0.48, "pill"),
            ],
        ),
        ConsoleDef(
            "pico8", "EmuDEN Fantasy PICO-8", "PICO-8", e + "pico8",
            0x1D2B53, 0x0D1428, 0xFF004D, 0xFFF1E8, screen_aspect=1.0,
            buttons=[
                Btn("o", "O", 0xFF004D, 0xFFF1E8, "right", 0.34, 0.58, 1.06, 1.06),
                Btn("x_pico8", "X", 0x29ADFF, 0xFFF1E8, "right", 0.72, 0.38, 1.06, 1.06),
                Btn("pause", "PAUSE", 0x5F574F, 0xFFF1E8, "foot", 0.50, 0.5, 1.15, 0.50, "pill"),
            ],
        ),
        ConsoleDef(
            "steam", "EmuDEN Pro Controller", "PRO CONTROLLER", e + "steam",
            0x1A1D24, 0x0E1014, 0x4A9EFF, 0x303440, 0x2E323E, 0x2E323E,
            dpad_primary_left=False, left_stick="concave", right_stick="concave",
            right_stick_rx=0.24, right_stick_ry=0.78, right_stick_scale=0.76, screen_aspect=16 / 9,
            buttons=[
                Btn("l2", "L2", 0x2A2F3A, 0xEAECEF, "lsh", 0.28, 0.5, 1.10, 0.66, "bumper"),
                Btn("l1", "L1", 0x353B48, 0xFFFFFF, "lsh", 0.72, 0.5, 1.14, 0.68, "bumper"),
                Btn("r1", "R1", 0x353B48, 0xFFFFFF, "rsh", 0.28, 0.5, 1.14, 0.68, "bumper"),
                Btn("r2", "R2", 0x2A2F3A, 0xEAECEF, "rsh", 0.72, 0.5, 1.10, 0.66, "bumper"),
                *diamond_buttons(0.60, 0.36, 0.20, 0.22, ("X", "A", "Y", "B"), ("x", "a", "y", "b"),
                                 (0x3478D8, 0x30A658, 0xE2B624, 0xDC4842), 0xFFFFFF, 0.84),
                Btn("select", "VIEW", 0x2E333E, 0xE4E8F0, "foot", 0.36, 0.5, 1.0, 0.48, "pill"),
                Btn("start", "MENU", 0x2E333E, 0xE4E8F0, "foot", 0.64, 0.5, 1.0, 0.48, "pill"),
            ],
        ),
    ]


def draw_centered_text(draw: ImageDraw.ImageDraw, cx: float, cy: float, text: str, font, color):
    bbox = draw.textbbox((0, 0), text, font=font)
    tw = bbox[2] - bbox[0]
    th = bbox[3] - bbox[1]
    draw.text((cx - tw / 2 - bbox[0], cy - th / 2 - bbox[1]), text, fill=color, font=font)


def draw_glyph(draw: ImageDraw.ImageDraw, glyph: str, cx: float, cy: float, r: float, color):
    w = max(3, int(r * 0.22))
    rad = r * 0.48
    if glyph == "ps_cross":
        draw.line((cx - rad, cy - rad, cx + rad, cy + rad), fill=color, width=w)
        draw.line((cx - rad, cy + rad, cx + rad, cy - rad), fill=color, width=w)
    elif glyph == "ps_circle":
        draw.ellipse((cx - rad, cy - rad, cx + rad, cy + rad), outline=color, width=w)
    elif glyph == "ps_square":
        s = rad * 0.88
        draw.rounded_rectangle((cx - s, cy - s, cx + s, cy + s), radius=3, outline=color, width=w)
    elif glyph == "ps_triangle":
        pts = [(cx, cy - rad * 0.95), (cx + rad * 0.95, cy + rad * 0.78), (cx - rad * 0.95, cy + rad * 0.78)]
        draw.polygon(pts, outline=color)
        for i in range(3):
            draw.line((pts[i], pts[(i + 1) % 3]), fill=color, width=w)
    elif glyph == "up":
        draw.line((cx - rad * 0.75, cy + rad * 0.3, cx, cy - rad * 0.45, cx + rad * 0.75, cy + rad * 0.3), fill=color, width=w)
    elif glyph == "down":
        draw.line((cx - rad * 0.75, cy - rad * 0.3, cx, cy + rad * 0.45, cx + rad * 0.75, cy - rad * 0.3), fill=color, width=w)
    elif glyph == "left":
        draw.line((cx + rad * 0.3, cy - rad * 0.75, cx - rad * 0.45, cy, cx + rad * 0.3, cy + rad * 0.75), fill=color, width=w)
    elif glyph == "right":
        draw.line((cx - rad * 0.3, cy - rad * 0.75, cx + rad * 0.45, cy, cx - rad * 0.3, cy + rad * 0.75), fill=color, width=w)


def draw_dpad(draw: ImageDraw.ImageDraw, cx: float, cy: float, r: float, style: str, fill_hex: int, alpha: int):
    base = hex_rgba(fill_hex, alpha)
    dark = scale_rgb(base, 0.56, int(alpha * 0.92))
    rim = lift_rgb(base, 36, int(alpha * 0.85))
    well = scale_rgb(base, 0.35, int(alpha * 0.48))

    # Recessed circular well
    draw.ellipse((cx - r, cy - r, cx + r, cy + r), fill=well, outline=scale_rgb(base, 0.25, int(alpha * 0.5)), width=2)

    if style == "disc":
        rr = r * 0.88
        draw.ellipse((cx - rr, cy - rr + 3, cx + rr, cy + rr + 3), fill=dark)
        draw.ellipse((cx - rr, cy - rr, cx + rr, cy + rr), fill=base, outline=rim, width=2)
        aw = r * 0.32
        sp = r * 0.68
        draw.rounded_rectangle((cx - aw / 2, cy - sp, cx + aw / 2, cy + sp), radius=aw * 0.28, fill=dark)
        draw.rounded_rectangle((cx - sp, cy - aw / 2, cx + sp, cy + aw / 2), radius=aw * 0.28, fill=dark)
    elif style == "split":
        kw, kh, off = r * 0.44, r * 0.50, r * 0.52
        for (x0, y0, x1, y1) in [
            (cx - kw / 2, cy - off - kh / 2, cx + kw / 2, cy - off + kh / 2),
            (cx - kw / 2, cy + off - kh / 2, cx + kw / 2, cy + off + kh / 2),
            (cx - off - kh / 2, cy - kw / 2, cx - off + kh / 2, cy + kw / 2),
            (cx + off - kh / 2, cy - kw / 2, cx + off + kh / 2, cy + kw / 2),
        ]:
            draw.rounded_rectangle((x0, y0 + 3, x1, y1 + 3), radius=6, fill=dark)
            draw.rounded_rectangle((x0, y0, x1, y1), radius=6, fill=base, outline=rim, width=2)
        return
    else:
        arm = r * 0.56
        sp = r * 0.90
        draw.rounded_rectangle((cx - arm / 2, cy - sp + 4, cx + arm / 2, cy + sp + 4), radius=10, fill=dark)
        draw.rounded_rectangle((cx - sp, cy - arm / 2 + 4, cx + sp, cy + arm / 2 + 4), radius=10, fill=dark)
        draw.rounded_rectangle((cx - arm / 2, cy - sp, cx + arm / 2, cy + sp), radius=10, fill=base, outline=rim, width=2)
        draw.rounded_rectangle((cx - sp, cy - arm / 2, cx + sp, cy + arm / 2), radius=10, fill=base, outline=rim, width=2)
        # Merge center cleanly
        draw.rectangle((cx - arm / 2 + 3, cy - arm / 2 + 3, cx + arm / 2 - 3, cy + arm / 2 - 3), fill=base)

    # Concave center dish + subtle grip arrows
    dish = r * 0.22
    draw.ellipse((cx - dish, cy - dish, cx + dish, cy + dish), fill=dark, outline=lift_rgb(base, 14, alpha), width=2)


def draw_stick_well(draw: ImageDraw.ImageDraw, cx: float, cy: float, r: float, style: str, fill_hex: int, alpha: int):
    base = hex_rgba(fill_hex, alpha)
    well = scale_rgb(base, 0.36, int(alpha * 0.72))
    ring = lift_rgb(base, 40, int(alpha * 0.85))
    inner = scale_rgb(base, 0.22, int(alpha * 0.85))
    draw.ellipse((cx - r, cy - r, cx + r, cy + r), fill=well)
    if style == "octagon":
        pts = [
            (cx + math.cos((i + 0.5) * math.pi / 4) * r * 0.94,
             cy + math.sin((i + 0.5) * math.pi / 4) * r * 0.94)
            for i in range(8)
        ]
        draw.polygon(pts, fill=inner, outline=ring)
        for i in range(8):
            draw.line((pts[i], pts[(i + 1) % 8]), fill=ring, width=3)
    else:
        draw.ellipse((cx - r * 0.94, cy - r * 0.94, cx + r * 0.94, cy + r * 0.94), fill=inner, outline=ring, width=3)


def make_thumbstick_png(fill_hex: int, style: str) -> bytes:
    sz = 160
    img = Image.new("RGBA", (sz, sz), (0, 0, 0, 0))
    draw = ImageDraw.Draw(img)
    cx = cy = sz / 2
    r = sz * 0.44
    base = hex_rgba(fill_hex, 245)
    dark = scale_rgb(base, 0.42, 235)
    hi = lift_rgb(base, 48, 250)
    # Shadow
    draw.ellipse((cx - r, cy - r + 5, cx + r, cy + r + 5), fill=(0, 0, 0, 120))
    # Cap body
    draw.ellipse((cx - r, cy - r, cx + r, cy + r), fill=base, outline=hi, width=4)
    if style == "arcade_ball":
        # Glossy ball-top specular dot
        draw.ellipse((cx - r * 0.56, cy - r * 0.58, cx - r * 0.08, cy - r * 0.14), fill=(255, 255, 255, 165))
    else:
        # Grip rim rings
        ir = r * 0.72
        draw.ellipse((cx - ir, cy - ir, cx + ir, cy + ir), fill=scale_rgb(base, 0.84, 245), outline=dark, width=3)
        ir2 = r * 0.44
        draw.ellipse((cx - ir2, cy - ir2, cx + ir2, cy + ir2), outline=lift_rgb(base, 22, 180), width=2)
    return encode_png(img)


def draw_button(
    draw: ImageDraw.ImageDraw,
    x: float,
    y: float,
    w: float,
    h: float,
    fill_hex: int,
    ink_hex: int,
    label: str,
    shape: str,
    glyph: str,
    alpha: int,
):
    base = hex_rgba(fill_hex, alpha)
    dark = scale_rgb(base, 0.44, int(alpha * 0.95))
    rim = lift_rgb(base, 42, int(alpha * 0.88))
    top_hi = lift_rgb(base, 65, int(alpha * 0.42))
    ink = hex_rgba(ink_hex, min(255, alpha + 25))

    if shape == "square_framed":
        pad = 6
        draw.rounded_rectangle((x - pad, y - pad, x + w + pad, y + h + pad), radius=10,
                               fill=(218, 218, 210, alpha), outline=(145, 145, 138, alpha), width=2)

    rad = min(w, h) / 2 if shape in ("circle", "square_framed") else (12 if shape == "bumper" else h / 2)
    # Drop shadow
    draw.rounded_rectangle((x, y + 4, x + w, y + h + 4), radius=rad, fill=(0, 0, 0, int(alpha * 0.38)))
    # Base bevel
    draw.rounded_rectangle((x, y + 2, x + w, y + h + 2), radius=rad, fill=dark)
    # Main face
    draw.rounded_rectangle((x, y, x + w, y + h), radius=rad, fill=base, outline=rim, width=2)
    # Subtle top specular highlight
    if w >= 24 and h >= 20:
        draw.rounded_rectangle((x + 4, y + 3, x + w - 4, y + h * 0.44), radius=max(4, rad * 0.65), fill=top_hi)

    cx, cy = x + w / 2, y + h / 2
    if glyph:
        draw_glyph(draw, glyph, cx, cy, min(w, h) * 0.48, ink)
    elif label:
        fs = int(max(14, min(h * 0.48, w * (0.44 if len(label) <= 2 else 0.25))))
        font = load_font(fs, bold=True)
        draw_centered_text(draw, cx, cy, label, font, ink)


def encode_png(img: Image.Image) -> bytes:
    q = img.quantize(colors=256, method=Image.Quantize.FASTOCTREE, dither=Image.Dither.NONE)
    buf = io.BytesIO()
    q.save(buf, format="PNG", optimize=True)
    return buf.getvalue()


def make_rep_portrait(c: ConsoleDef) -> Tuple[bytes, dict, List[Tuple[str, int, str]]]:
    """Builds 750x1624 (2x of 375x812) portrait handheld skin PNG + Delta representation JSON."""
    img = Image.new("RGBA", (PW * SCALE, PH * SCALE), (0, 0, 0, 0))
    draw = ImageDraw.Draw(img)
    S = SCALE

    shell = hex_rgba(c.shell_bg)
    bezel = hex_rgba(c.bezel_bg)
    trim = hex_rgba(c.trim)
    has_sh = any(b.zone in ("lsh", "rsh") for b in c.buttons)

    # Split vertical geometry: upper bezel/screen zone + lower tactile controller deck.
    deck_top = 456 if c.dual_screen else 432

    # Draw full handheld chassis
    draw.rectangle((0, 0, PW * S, deck_top * S), fill=bezel)
    draw.rectangle((0, deck_top * S, PW * S, PH * S), fill=shell)
    # Subtle brushed/satin sheen gradient stripes on deck
    draw.rectangle((0, deck_top * S, PW * S, (deck_top + 4) * S), fill=lift_rgb(shell, 28))
    draw.rectangle((0, (deck_top + 4) * S, PW * S, (deck_top + 6) * S), fill=scale_rgb(shell, 0.72))

    # Hardware shell accents
    if c.accent == "woodgrain":
        draw.rectangle((0, (deck_top + 5) * S, PW * S, (deck_top + 17) * S), fill=trim)
        for yy in range(deck_top + 7, deck_top + 17, 3):
            draw.line((0, yy * S, PW * S, yy * S), fill=scale_rgb(trim, 0.78), width=2)
    elif c.accent == "metal":
        draw.rectangle((0, (deck_top + 5) * S, PW * S, (deck_top + 13) * S), fill=trim)
        draw.line((0, (deck_top + 7) * S, PW * S, (deck_top + 7) * S), fill=lift_rgb(trim, 40), width=2)
    elif c.accent == "red_stripe":
        draw.rectangle((0, (deck_top + 6) * S, PW * S, (deck_top + 10) * S), fill=trim)
    elif c.accent == "psp_ring":
        draw.rounded_rectangle((12 * S, (deck_top + 10) * S, (PW - 12) * S, (PH - 14) * S),
                               radius=22 * S, outline=(trim[0], trim[1], trim[2], 110), width=3)
    elif c.accent == "gb_slots":
        for i in range(6):
            sx = (PW - 72 + i * 10) * S
            sy = (PH - 42) * S
            draw.line((sx, sy + 18 * S, sx + 10 * S, sy), fill=scale_rgb(shell, 0.54), width=5)
    elif c.accent == "ds_dots":
        for bx in (18, PW - 44):
            for r_i in range(2):
                for c_i in range(4):
                    px = (bx + c_i * 7) * S
                    py = (deck_top + 48 + r_i * 7) * S
                    draw.ellipse((px, py, px + 5, py + 5), fill=scale_rgb(shell, 0.50))
    elif c.accent == "swirl":
        draw.ellipse((14 * S, (deck_top + 15) * S, 24 * S, (deck_top + 25) * S), fill=trim)

    # Power LED + console nameplate badge
    tx = 16 + (14 if c.accent == "swirl" else 0)
    if c.power_led:
        draw.ellipse((tx * S, (deck_top + 17) * S, (tx + 7) * S, (deck_top + 24) * S), fill=(54, 224, 108, 255))
        tx += 12
    badge_ink = (42, 46, 56, 235) if luma(shell) > 140 else (210, 216, 228, 235)
    draw.text((tx * S, (deck_top + 13) * S), c.badge, fill=badge_ink, font=load_font(11 * S, bold=True))

    # Screen cutout(s) in upper bezel with transparent alpha window!
    screens_json = []
    if c.dual_screen:
        # Two stacked screens with slim bezel divider
        sc_w = 278
        sc_h = int(sc_w / (4.0 / 3.0))  # 208 -> two screens fit nicely inside 440px
        sc_h = min(192, sc_h)
        sc_w = int(sc_h * (4.0 / 3.0))
        sx = (PW - sc_w) // 2
        y1 = 36
        y2 = y1 + sc_h + 14
        for (sy, in_y) in [(y1, 0), (y2, 192)]:
            draw.rounded_rectangle(((sx - 5) * S, (sy - 5) * S, (sx + sc_w + 5) * S, (sy + sc_h + 5) * S),
                                   radius=10 * S, fill=(10, 12, 16, 255), outline=lift_rgb(bezel, 34), width=3)
            draw.rectangle((sx * S, sy * S, (sx + sc_w) * S, (sy + sc_h) * S), fill=(0, 0, 0, 0))
            screens_json.append({
                "inputFrame": {"x": 0, "y": in_y, "width": 256, "height": 192},
                "outputFrame": {"x": sx, "y": sy, "width": sc_w, "height": sc_h},
            })
    else:
        max_w = PW - 28
        max_h = deck_top - 64
        if max_w / max_h > c.screen_aspect:
            sc_h = int(max_h)
            sc_w = int(sc_h * c.screen_aspect)
        else:
            sc_w = int(max_w)
            sc_h = int(sc_w / c.screen_aspect)
        sx = (PW - sc_w) // 2
        sy = 42 + (max_h - sc_h) // 2
        draw.rounded_rectangle(((sx - 7) * S, (sy - 7) * S, (sx + sc_w + 7) * S, (sy + sc_h + 7) * S),
                               radius=12 * S, fill=(10, 12, 16, 255), outline=lift_rgb(bezel, 38), width=3)
        draw.rectangle((sx * S, sy * S, (sx + sc_w) * S, (sy + sc_h) * S), fill=(0, 0, 0, 0))
        screens_json.append({
            "outputFrame": {"x": sx, "y": sy, "width": sc_w, "height": sc_h},
        })

    items_json = []
    thumbs_needed: List[Tuple[str, int, str]] = []

    # Utility strip along top-right of deck (SAVE, LOAD, FF, MENU, plus SWAP on dual screen)
    util_fill = 0x363A44 if luma(shell) > 140 else 0x2B303C
    utils = []
    if c.dual_screen:
        utils.append(("swapScreens", "SWP", 34))
    utils += [
        ("quickSave", "SV", 30),
        ("quickLoad", "LD", 30),
        ("toggleFastForward", "FF", 30),
        ("menu", "MENU", 46),
    ]
    ux = PW - 12
    uy = deck_top + 10
    for inp, lbl, uw in reversed(utils):
        ux -= uw
        draw_button(draw, ux * S, uy * S, uw * S, 22 * S, util_fill, 0xF5F7FB, lbl, "pill", "", 245)
        items_json.append({
            "inputs": [inp],
            "frame": {"x": ux, "y": uy, "width": uw, "height": 22},
            "extendedEdges": {"top": 6, "bottom": 6, "left": 3, "right": 3},
        })
        ux -= 5

    # Control regions in logical 375x812 space
    sh_y = deck_top + 40
    sh_h = 28 if has_sh else 0
    foot_h = 30
    foot_y = PH - 46
    body_top = sh_y + (sh_h + 10 if has_sh else 4)
    body_h = foot_y - 12 - body_top

    left_z = (12.0, float(body_top), 166.0, float(body_h))
    right_z = (188.0, float(body_top), 175.0, float(body_h))
    lsh_z = (12.0, float(sh_y), 152.0, float(sh_h))
    rsh_z = (PW - 12.0 - 152.0, float(sh_y), 152.0, float(sh_h))
    foot_z = (44.0, float(foot_y), PW - 88.0, float(foot_h))

    # Left D-pad and/or Left Stick
    has_ldpad = c.dpad != "none"
    has_lstick = c.left_stick != "none"
    if has_ldpad and has_lstick:
        uy_p = left_z[1] + left_z[3] * 0.27
        ly_p = left_z[1] + left_z[3] * 0.76
        r = min((ly_p - uy_p) * 0.44, 46.0)
        ux_p = left_z[0] + left_z[2] * 0.46
        lx_p = left_z[0] + left_z[2] * 0.52
        d_pos = (ux_p, uy_p, r) if c.dpad_primary_left else (lx_p, ly_p, r * 0.92)
        s_pos = (lx_p, ly_p, r * 0.92) if c.dpad_primary_left else (ux_p, uy_p, r * 0.98)
        draw_dpad(draw, d_pos[0] * S, d_pos[1] * S, d_pos[2] * S, c.dpad, c.dpad_fill, 250)
        items_json.append({
            "inputs": {"up": "up", "down": "down", "left": "left", "right": "right"},
            "frame": {"x": round(d_pos[0] - d_pos[2], 1), "y": round(d_pos[1] - d_pos[2], 1),
                      "width": round(d_pos[2] * 2, 1), "height": round(d_pos[2] * 2, 1)},
            "extendedEdges": {"top": 12, "bottom": 12, "left": 12, "right": 12},
        })
        draw_stick_well(draw, s_pos[0] * S, s_pos[1] * S, s_pos[2] * S, c.left_stick, c.stick_fill, 250)
        cap_d = round(s_pos[2] * 1.24, 1)
        items_json.append({
            "inputs": {"up": "leftThumbstickUp", "down": "leftThumbstickDown",
                       "left": "leftThumbstickLeft", "right": "leftThumbstickRight"},
            "frame": {"x": round(s_pos[0] - s_pos[2], 1), "y": round(s_pos[1] - s_pos[2], 1),
                      "width": round(s_pos[2] * 2, 1), "height": round(s_pos[2] * 2, 1)},
            "extendedEdges": {"top": 12, "bottom": 12, "left": 12, "right": 12},
            "thumbstick": {"name": "thumbstick.png", "width": cap_d, "height": cap_d},
        })
        thumbs_needed.append(("thumbstick.png", c.stick_fill, c.left_stick))
    elif has_ldpad:
        r = 58.0
        cx_p, cy_p = left_z[0] + left_z[2] * 0.48, left_z[1] + left_z[3] * 0.50
        draw_dpad(draw, cx_p * S, cy_p * S, r * S, c.dpad, c.dpad_fill, 250)
        items_json.append({
            "inputs": {"up": "up", "down": "down", "left": "left", "right": "right"},
            "frame": {"x": round(cx_p - r, 1), "y": round(cy_p - r, 1), "width": r * 2, "height": r * 2},
            "extendedEdges": {"top": 14, "bottom": 14, "left": 14, "right": 14},
        })
    elif has_lstick:
        r = 56.0
        cx_p, cy_p = left_z[0] + left_z[2] * 0.48, left_z[1] + left_z[3] * 0.50
        draw_stick_well(draw, cx_p * S, cy_p * S, r * S, c.left_stick, c.stick_fill, 250)
        cap_d = round(r * 1.22, 1)
        items_json.append({
            "inputs": {"up": "leftThumbstickUp", "down": "leftThumbstickDown",
                       "left": "leftThumbstickLeft", "right": "leftThumbstickRight"},
            "frame": {"x": round(cx_p - r, 1), "y": round(cy_p - r, 1), "width": r * 2, "height": r * 2},
            "extendedEdges": {"top": 14, "bottom": 14, "left": 14, "right": 14},
            "thumbstick": {"name": "thumbstick.png", "width": cap_d, "height": cap_d},
        })
        thumbs_needed.append(("thumbstick.png", c.stick_fill, c.left_stick))

    # Optional Right Stick or Right D-Pad
    if c.right_stick != "none":
        r = max(22.0, 42.0 * c.right_stick_scale)
        cx_p = right_z[0] + right_z[2] * c.right_stick_rx
        cy_p = right_z[1] + right_z[3] * c.right_stick_ry
        draw_stick_well(draw, cx_p * S, cy_p * S, r * S, c.right_stick, c.cstick_fill, 250)
        cap_name = "cstick.png" if c.cstick_fill != c.stick_fill else "thumbstick.png"
        cap_d = round(r * 1.22, 1)
        items_json.append({
            "inputs": {"up": "rightThumbstickUp", "down": "rightThumbstickDown",
                       "left": "rightThumbstickLeft", "right": "rightThumbstickRight"},
            "frame": {"x": round(cx_p - r, 1), "y": round(cy_p - r, 1), "width": r * 2, "height": r * 2},
            "extendedEdges": {"top": 10, "bottom": 10, "left": 10, "right": 10},
            "thumbstick": {"name": cap_name, "width": cap_d, "height": cap_d},
        })
        thumbs_needed.append((cap_name, c.cstick_fill, c.right_stick))

    if c.right_dpad:
        r = 40.0
        cx_p = right_z[0] + right_z[2] * 0.56
        cy_p = right_z[1] + right_z[3] * 0.28
        draw_dpad(draw, cx_p * S, cy_p * S, r * S, c.dpad, c.dpad_fill, 250)
        items_json.append({
            "inputs": {"up": "rightThumbstickUp", "down": "rightThumbstickDown",
                       "left": "rightThumbstickLeft", "right": "rightThumbstickRight"},
            "frame": {"x": round(cx_p - r, 1), "y": round(cy_p - r, 1), "width": r * 2, "height": r * 2},
            "extendedEdges": {"top": 10, "bottom": 10, "left": 10, "right": 10},
        })

    # Console buttons
    face_u = 24.0
    for b in c.buttons:
        if b.zone == "right":
            cx_p = right_z[0] + right_z[2] * b.rx
            cy_p = right_z[1] + right_z[3] * b.ry
            bw, bh = face_u * 2.0 * b.w_scale, face_u * 2.0 * b.h_scale
        elif b.zone == "lsh":
            cx_p = lsh_z[0] + lsh_z[2] * b.rx
            cy_p = lsh_z[1] + lsh_z[3] * b.ry
            bw, bh = min(lsh_z[2] * 0.54, 48.0 * b.w_scale), min(lsh_z[3], 36.0 * b.h_scale)
        elif b.zone == "rsh":
            cx_p = rsh_z[0] + rsh_z[2] * b.rx
            cy_p = rsh_z[1] + rsh_z[3] * b.ry
            bw, bh = min(rsh_z[2] * 0.54, 48.0 * b.w_scale), min(rsh_z[3], 36.0 * b.h_scale)
        else:
            cx_p = foot_z[0] + foot_z[2] * b.rx
            cy_p = foot_z[1] + foot_z[3] * b.ry
            bw, bh = min(foot_z[2] * 0.36, 58.0 * b.w_scale), min(foot_z[3], 44.0 * b.h_scale)

        bx, by = cx_p - bw / 2, cy_p - bh / 2
        draw_button(draw, bx * S, by * S, bw * S, bh * S, b.fill, b.ink, b.label, b.shape, b.glyph, 250)
        items_json.append({
            "inputs": [b.input_name],
            "frame": {"x": round(bx, 1), "y": round(by, 1), "width": round(bw, 1), "height": round(bh, 1)},
            "extendedEdges": {"top": 8, "bottom": 8, "left": 8, "right": 8},
        })

    rep = {
        "assets": {"large": "portrait.png"},
        "translucent": False,
        "mappingSize": {"width": PW, "height": PH},
        "extendedEdges": {"top": 6, "bottom": 6, "left": 6, "right": 6},
        "screens": screens_json,
        "items": items_json,
    }
    return encode_png(img), rep, thumbs_needed


def make_rep_landscape(c: ConsoleDef) -> Tuple[bytes, dict]:
    """Builds 1624x750 (2x of 812x375) translucent landscape overlay PNG + Delta representation JSON."""
    img = Image.new("RGBA", (LW * SCALE, LH * SCALE), (0, 0, 0, 0))
    draw = ImageDraw.Draw(img)
    S = SCALE
    A = 198  # sleek translucent overlay alpha

    items_json = []

    # Top-center compact translucent utility bar
    utils = []
    if c.dual_screen:
        utils.append(("swapScreens", "SWP", 42))
    utils += [
        ("quickSave", "SV", 34),
        ("quickLoad", "LD", 34),
        ("toggleFastForward", "FF", 34),
        ("menu", "MENU", 52),
    ]
    total_w = sum(u[2] for u in utils) + 6 * (len(utils) - 1)
    ux = (LW - total_w) / 2
    uy = 12
    for inp, lbl, uw in utils:
        draw_button(draw, ux * S, uy * S, uw * S, 24 * S, 0x181C26, 0xF5F7FB, lbl, "pill", "", 190)
        items_json.append({
            "inputs": [inp],
            "frame": {"x": round(ux, 1), "y": uy, "width": uw, "height": 24},
            "extendedEdges": {"top": 6, "bottom": 6, "left": 4, "right": 4},
        })
        ux += uw + 6

    left_z = (26.0, 118.0, 198.0, 224.0)
    right_z = (LW - 26.0 - 198.0, 118.0, 198.0, 224.0)
    lsh_z = (26.0, 20.0, 178.0, 32.0)
    rsh_z = (LW - 26.0 - 178.0, 20.0, 178.0, 32.0)
    foot_z = (LW / 2 - 110.0, LH - 40.0, 220.0, 28.0)

    # Left D-pad and/or Left Stick
    has_ldpad = c.dpad != "none"
    has_lstick = c.left_stick != "none"
    if has_ldpad and has_lstick:
        uy_p = left_z[1] + left_z[3] * 0.28
        ly_p = left_z[1] + left_z[3] * 0.77
        r = 44.0
        ux_p = left_z[0] + left_z[2] * 0.44
        lx_p = left_z[0] + left_z[2] * 0.52
        d_pos = (ux_p, uy_p, r) if c.dpad_primary_left else (lx_p, ly_p, r * 0.92)
        s_pos = (lx_p, ly_p, r * 0.92) if c.dpad_primary_left else (ux_p, uy_p, r * 0.96)
        draw_dpad(draw, d_pos[0] * S, d_pos[1] * S, d_pos[2] * S, c.dpad, c.dpad_fill, A)
        items_json.append({
            "inputs": {"up": "up", "down": "down", "left": "left", "right": "right"},
            "frame": {"x": round(d_pos[0] - d_pos[2], 1), "y": round(d_pos[1] - d_pos[2], 1),
                      "width": round(d_pos[2] * 2, 1), "height": round(d_pos[2] * 2, 1)},
            "extendedEdges": {"top": 12, "bottom": 12, "left": 12, "right": 12},
        })
        draw_stick_well(draw, s_pos[0] * S, s_pos[1] * S, s_pos[2] * S, c.left_stick, c.stick_fill, A)
        cap_d = round(s_pos[2] * 1.24, 1)
        items_json.append({
            "inputs": {"up": "leftThumbstickUp", "down": "leftThumbstickDown",
                       "left": "leftThumbstickLeft", "right": "leftThumbstickRight"},
            "frame": {"x": round(s_pos[0] - s_pos[2], 1), "y": round(s_pos[1] - s_pos[2], 1),
                      "width": round(s_pos[2] * 2, 1), "height": round(s_pos[2] * 2, 1)},
            "extendedEdges": {"top": 12, "bottom": 12, "left": 12, "right": 12},
            "thumbstick": {"name": "thumbstick.png", "width": cap_d, "height": cap_d},
        })
    elif has_ldpad:
        r = 60.0
        cx_p, cy_p = left_z[0] + left_z[2] * 0.45, left_z[1] + left_z[3] * 0.52
        draw_dpad(draw, cx_p * S, cy_p * S, r * S, c.dpad, c.dpad_fill, A)
        items_json.append({
            "inputs": {"up": "up", "down": "down", "left": "left", "right": "right"},
            "frame": {"x": round(cx_p - r, 1), "y": round(cy_p - r, 1), "width": r * 2, "height": r * 2},
            "extendedEdges": {"top": 14, "bottom": 14, "left": 14, "right": 14},
        })
    elif has_lstick:
        r = 58.0
        cx_p, cy_p = left_z[0] + left_z[2] * 0.45, left_z[1] + left_z[3] * 0.52
        draw_stick_well(draw, cx_p * S, cy_p * S, r * S, c.left_stick, c.stick_fill, A)
        cap_d = round(r * 1.22, 1)
        items_json.append({
            "inputs": {"up": "leftThumbstickUp", "down": "leftThumbstickDown",
                       "left": "leftThumbstickLeft", "right": "leftThumbstickRight"},
            "frame": {"x": round(cx_p - r, 1), "y": round(cy_p - r, 1), "width": r * 2, "height": r * 2},
            "extendedEdges": {"top": 14, "bottom": 14, "left": 14, "right": 14},
            "thumbstick": {"name": "thumbstick.png", "width": cap_d, "height": cap_d},
        })

    if c.right_stick != "none":
        r = max(22.0, 42.0 * c.right_stick_scale)
        cx_p = right_z[0] + right_z[2] * c.right_stick_rx
        cy_p = right_z[1] + right_z[3] * c.right_stick_ry
        draw_stick_well(draw, cx_p * S, cy_p * S, r * S, c.right_stick, c.cstick_fill, A)
        cap_name = "cstick.png" if c.cstick_fill != c.stick_fill else "thumbstick.png"
        cap_d = round(r * 1.22, 1)
        items_json.append({
            "inputs": {"up": "rightThumbstickUp", "down": "rightThumbstickDown",
                       "left": "rightThumbstickLeft", "right": "rightThumbstickRight"},
            "frame": {"x": round(cx_p - r, 1), "y": round(cy_p - r, 1), "width": r * 2, "height": r * 2},
            "extendedEdges": {"top": 10, "bottom": 10, "left": 10, "right": 10},
            "thumbstick": {"name": cap_name, "width": cap_d, "height": cap_d},
        })

    if c.right_dpad:
        r = 42.0
        cx_p = right_z[0] + right_z[2] * 0.56
        cy_p = right_z[1] + right_z[3] * 0.28
        draw_dpad(draw, cx_p * S, cy_p * S, r * S, c.dpad, c.dpad_fill, A)
        items_json.append({
            "inputs": {"up": "rightThumbstickUp", "down": "rightThumbstickDown",
                       "left": "rightThumbstickLeft", "right": "rightThumbstickRight"},
            "frame": {"x": round(cx_p - r, 1), "y": round(cy_p - r, 1), "width": r * 2, "height": r * 2},
            "extendedEdges": {"top": 10, "bottom": 10, "left": 10, "right": 10},
        })

    face_u = 25.0
    for b in c.buttons:
        if b.zone == "right":
            cx_p = right_z[0] + right_z[2] * b.rx
            cy_p = right_z[1] + right_z[3] * b.ry
            bw, bh = face_u * 2.0 * b.w_scale, face_u * 2.0 * b.h_scale
        elif b.zone == "lsh":
            cx_p = lsh_z[0] + lsh_z[2] * b.rx
            cy_p = lsh_z[1] + lsh_z[3] * b.ry
            bw, bh = min(lsh_z[2] * 0.52, 56.0 * b.w_scale), min(lsh_z[3], 34.0 * b.h_scale)
        elif b.zone == "rsh":
            cx_p = rsh_z[0] + rsh_z[2] * b.rx
            cy_p = rsh_z[1] + rsh_z[3] * b.ry
            bw, bh = min(rsh_z[2] * 0.52, 56.0 * b.w_scale), min(rsh_z[3], 34.0 * b.h_scale)
        else:
            cx_p = foot_z[0] + foot_z[2] * b.rx
            cy_p = foot_z[1] + foot_z[3] * b.ry
            bw, bh = min(foot_z[2] * 0.36, 56.0 * b.w_scale), min(foot_z[3], 38.0 * b.h_scale)

        bx, by = cx_p - bw / 2, cy_p - bh / 2
        draw_button(draw, bx * S, by * S, bw * S, bh * S, b.fill, b.ink, b.label, b.shape, b.glyph, A)
        items_json.append({
            "inputs": [b.input_name],
            "frame": {"x": round(bx, 1), "y": round(by, 1), "width": round(bw, 1), "height": round(bh, 1)},
            "extendedEdges": {"top": 8, "bottom": 8, "left": 8, "right": 8},
        })

    rep = {
        "assets": {"large": "landscape.png"},
        "translucent": True,
        "mappingSize": {"width": LW, "height": LH},
        "extendedEdges": {"top": 6, "bottom": 6, "left": 6, "right": 6},
        "items": items_json,
    }
    return encode_png(img), rep


def main() -> None:
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    catalog = build_catalog()
    total_bytes = 0
    for c in catalog:
        p_png, p_rep, thumbs = make_rep_portrait(c)
        l_png, l_rep = make_rep_landscape(c)
        info = {
            "name": c.skin_name,
            "identifier": f"io.github.denarmo.emuden.skin.{c.system_id}",
            "gameTypeIdentifier": c.game_type,
            "debug": False,
            "representations": {
                "iphone": {
                    "edgeToEdge": {"portrait": p_rep, "landscape": l_rep},
                    "standard": {"portrait": p_rep, "landscape": l_rep},
                }
            },
        }
        out_path = OUT_DIR / f"{c.system_id}.deltaskin"
        with zipfile.ZipFile(out_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
            zf.writestr("info.json", json.dumps(info, indent=2))
            zf.writestr("portrait.png", p_png)
            zf.writestr("landscape.png", l_png)
            written_thumbs = set()
            for tname, tfill, tstyle in thumbs:
                if tname not in written_thumbs:
                    zf.writestr(tname, make_thumbstick_png(tfill, tstyle))
                    written_thumbs.add(tname)
        sz = out_path.stat().st_size
        total_bytes += sz
    print(f"Generated {len(catalog)} .deltaskin packages in {OUT_DIR} ({total_bytes / 1024:.1f} KiB total)")


if __name__ == "__main__":
    main()
