#!/usr/bin/env python3
"""
Dribbble-style Frosted Glass / Liquid Glass (Glassmorphism) App Icon Generator
for SMARTPHONEMINI (ESP32-S3 + LVGL 9.6, 56x56 RGB565A8).

Pure Python (zero external dependencies):
- Analytical Signed Distance Field (SDF) vector rendering with 2x2 supersampling
- True superellipse squircle silhouette + luminous Fresnel glass rim bevel
- Translucent frosted-glass plate (alpha ~ 170..220) so live wallpaper refracts through
- Dual-layer glassmorphic motif: glowing colored back-bloom + crisp frosted-white front glyph
- Bayer 4x4 dithering to RGB565A8 (0 banding on 16-bit ILI9341 IPS display)
- Also renders a visual PNG preview sheet over the Aurora & Ocean wallpapers
"""
import math
import os
import struct
import zlib

SZ = 56
HALF = SZ / 2.0

BAYER4 = [
    [0, 8, 2, 10],
    [12, 4, 14, 6],
    [3, 11, 1, 9],
    [15, 7, 13, 5],
]


def clamp(v, lo=0.0, hi=1.0):
    return lo if v < lo else (hi if v > hi else v)


def smoothstep(e0, e1, x):
    t = clamp((x - e0) / (e1 - e0))
    return t * t * (3.0 - 2.0 * t)


def mix(a, b, t):
    return a + (b - a) * t


def mix3(c1, c2, t):
    return (mix(c1[0], c2[0], t), mix(c1[1], c2[1], t), mix(c1[2], c2[2], t))


def over(bg, fg):
    """Standard Porter-Duff src-over for (r,g,b,a) in 0..1."""
    fa = fg[3]
    ba = bg[3]
    oa = fa + ba * (1.0 - fa)
    if oa < 1e-6:
        return (0.0, 0.0, 0.0, 0.0)
    r = (fg[0] * fa + bg[0] * ba * (1.0 - fa)) / oa
    g = (fg[1] * fa + bg[1] * ba * (1.0 - fa)) / oa
    b = (fg[2] * fa + bg[2] * ba * (1.0 - fa)) / oa
    return (r, g, b, oa)


def add_glow(bg, col, intensity):
    """Additive light bloom inside the glass."""
    return (
        clamp(bg[0] + col[0] * intensity),
        clamp(bg[1] + col[1] * intensity),
        clamp(bg[2] + col[2] * intensity),
        bg[3],
    )


# ---------------- SDF primitives (coords centered at 0,0, in pixels) ----------------

def sd_circle(x, y, cx, cy, r):
    return math.hypot(x - cx, y - cy) - r


def sd_rbox(x, y, cx, cy, bx, by, r):
    dx = abs(x - cx) - (bx - r)
    dy = abs(y - cy) - (by - r)
    return math.hypot(max(dx, 0.0), max(dy, 0.0)) + min(max(dx, dy), 0.0) - r


def sd_squircle(x, y, half, power=4.4):
    ax = abs(x) / half
    ay = abs(y) / half
    return (ax ** power + ay ** power) ** (1.0 / power) * half - half


def sd_segment(x, y, ax, ay, bx, by, r=0.0):
    pax, pay = x - ax, y - ay
    bax, bay = bx - ax, by - ay
    denom = bax * bax + bay * bay
    h = clamp((pax * bax + pay * bay) / denom) if denom > 1e-9 else 0.0
    return math.hypot(pax - bax * h, pay - bay * h) - r


def sd_triangle(x, y, p0, p1, p2):
    def edge(a, b):
        ex, ey = b[0] - a[0], b[1] - a[1]
        vx, vy = x - a[0], y - a[1]
        denom = ex * ex + ey * ey
        t = clamp((vx * ex + vy * ey) / denom) if denom > 1e-9 else 0.0
        px, py = vx - ex * t, vy - ey * t
        d2 = px * px + py * py
        cross = ex * vy - ey * vx
        return d2, cross

    d0, c0 = edge(p0, p1)
    d1, c1 = edge(p1, p2)
    d2, c2 = edge(p2, p0)
    d = math.sqrt(min(d0, d1, d2))
    inside = (c0 >= 0 and c1 >= 0 and c2 >= 0) or (c0 <= 0 and c1 <= 0 and c2 <= 0)
    return -d if inside else d


def sd_star4(x, y, cx, cy, r_outer, sharpness=0.28):
    px, py = abs(x - cx), abs(y - cy)
    # 4-point sparkle star via concave astroid-like curve
    u = px / r_outer
    v = py / r_outer
    d = (u ** 0.58 + v ** 0.58) ** (1.0 / 0.58) - 1.0
    return d * r_outer * sharpness


def sd_ring(x, y, cx, cy, r, thick):
    return abs(math.hypot(x - cx, y - cy) - r) - thick


def sd_rot(x, y, cx, cy, deg):
    rad = math.radians(deg)
    ca, sa = math.cos(rad), math.sin(rad)
    dx, dy = x - cx, y - cy
    return dx * ca + dy * sa, -dx * sa + dy * ca


def cov(d, aa=0.85):
    return clamp(0.5 - d / aa)


def frost_noise(x, y):
    # Subtle deterministic frosted micro-grain
    v = math.sin(x * 12.9898 + y * 78.233) * 43758.5453
    return (v - math.floor(v)) - 0.5


# ---------------- Frosted Glass Base Plate ----------------

def render_glass_base(x, y, accent1, accent2, dark_tint=(0.08, 0.11, 0.19)):
    """Dribbble Liquid/Frosted Glass squircle plate with Fresnel rim & caustic glow."""
    d = sd_squircle(x, y, 25.4, power=4.4)
    if d > 2.6:
        return (0.0, 0.0, 0.0, 0.0)

    # Soft bottom drop shadow outside the squircle
    if d > 0.0:
        d_sh = sd_squircle(x, y - 1.3, 25.2, power=4.4)
        sh_a = clamp(math.exp(-max(d_sh, 0.0) * 1.45) * 0.34)
        # Anti-aliased transition right at the rim
        edge = cov(d, 0.95)
        if edge <= 0.001:
            return (0.02, 0.03, 0.07, sh_a)

    edge = cov(d, 0.95)
    # Normalized coords -1..1
    nx = x / 26.0
    ny = y / 26.0

    # 1. Translucent smoked frosted glass base (lets live wallpaper softly refract through!)
    # Diagonal blend between dark frosted glass and subtle accent tint
    diag = clamp((nx * 0.55 + ny * 0.75 + 1.0) * 0.5)
    tint = mix3(accent1, accent2, diag)
    base_col = mix3(dark_tint, tint, 0.28)

    # 2. Inner colored light bloom (bottom-right + soft top-left secondary caustic)
    g1 = math.exp(-((x - 7.5) ** 2 + (y - 8.5) ** 2) / 290.0)
    g2 = math.exp(-((x + 9.0) ** 2 + (y + 9.5) ** 2) / 340.0)
    base_col = (
        clamp(base_col[0] + accent2[0] * g1 * 0.42 + accent1[0] * g2 * 0.28),
        clamp(base_col[1] + accent2[1] * g1 * 0.42 + accent1[1] * g2 * 0.28),
        clamp(base_col[2] + accent2[2] * g1 * 0.42 + accent1[2] * g2 * 0.28),
    )

    # 3. Diagonal frosted glass specular reflection (crisp, refined top-left sweep)
    sheen_band = smoothstep(0.65, -0.85, nx * 0.65 + ny * 0.85)
    top_dome = math.exp(-((x + 5.0) ** 2 / 300.0 + (y + 20.0) ** 2 / 75.0))
    spec = sheen_band * 0.14 + top_dome * 0.16

    # Micro-frost grain
    grain = frost_noise(x, y) * 0.020
    col = (
        clamp(base_col[0] + spec + grain),
        clamp(base_col[1] + spec + grain),
        clamp(base_col[2] + spec * 1.04 + grain),
    )

    # Frosted plate alpha (~180..210/255 = genuinely translucent glass on dark wallpapers!)
    plate_a = mix(0.73, 0.83, sheen_band * 0.35 + g1 * 0.35)

    # 4. Crisp 1.3px luminous Fresnel glass bevel rim (sharp white top-left, colored caustic bottom-right)
    rim_mask = smoothstep(-1.75, -0.45, d) * smoothstep(0.55, -0.30, d)
    tl_weight = clamp((-nx * 0.72 - ny * 0.76 + 0.45) * 0.95)
    br_weight = clamp((nx * 0.65 + ny * 0.75 + 0.25) * 0.82)
    rim_col = mix3(mix3((0.74, 0.86, 1.0), tint, 0.58), (1.0, 1.0, 1.0), tl_weight)
    rim_strength = clamp(tl_weight * 0.82 + br_weight * 0.50 + 0.12)
    col = mix3(col, rim_col, rim_mask * rim_strength)
    plate_a = clamp(plate_a + rim_mask * 0.22)

    # Subtle inner hairline glow just inside top edge
    top_pill = math.exp(-((x) ** 2 / 120.0 + (y + 24.1) ** 2 / 1.1)) * 0.40
    col = (clamp(col[0] + top_pill), clamp(col[1] + top_pill), clamp(col[2] + top_pill))

    # Composite edge AA with soft exterior drop shadow
    if d > -0.6:
        d_sh = sd_squircle(x, y - 1.3, 25.2, power=4.4)
        sh_a = clamp(math.exp(-max(d_sh, 0.0) * 1.45) * 0.34)
        bg_sh = (0.02, 0.03, 0.07, sh_a)
        fg_pl = (col[0], col[1], col[2], plate_a * edge)
        return over(bg_sh, fg_pl)

    return (col[0], col[1], col[2], plate_a)


def glass_glyph(bg, x, y, d_front, d_back=None, back_col=(0.2, 0.7, 1.0), back_col2=None,
                front_opa=0.90, back_glow=0.55, tint_front=(0.94, 0.98, 1.0)):
    """
    Composite signature Dribbble 2-layer glassmorphic glyph:
    - Back vibrant colored glowing shape (soft bloom + solid/glossy core)
    - Front translucent frosted-white glass shape with inner specular bevel & soft drop shadow
    """
    out = bg
    if d_back is not None:
        # Soft luminous glow bleeding into the frosted glass plate
        glow = math.exp(-max(d_back, 0.0) ** 2 / 26.0) * back_glow
        bc = back_col if back_col2 is None else mix3(back_col, back_col2, clamp((x + y + 24.0) / 48.0))
        out = add_glow(out, bc, glow * 0.65)
        c_b = cov(d_back, 0.9)
        if c_b > 0.001:
            # Vibrant glossy back shape with top highlight
            hi = clamp((-y + 12.0) / 30.0) * 0.25
            bcol = (clamp(bc[0] + hi), clamp(bc[1] + hi), clamp(bc[2] + hi))
            out = over(out, (bcol[0], bcol[1], bcol[2], c_b * 0.94))

    if d_front is not None:
        # Soft drop shadow under front glass piece (creates floating 3D separation!)
        # Approximate shadow by sampling slightly shifted distance via simple falloff
        sh = math.exp(-max(d_front, 0.0) ** 2 / 7.5) * 0.26
        if d_front > -0.2:
            out = over(out, (0.02, 0.04, 0.10, sh))
        c_f = cov(d_front, 0.85)
        if c_f > 0.001:
            # Frosted white glass gradient (brighter top, cooler translucent bottom)
            grad = clamp((y + 16.0) / 32.0)
            fcol = mix3((1.0, 1.0, 1.0), tint_front, grad * 0.7)
            # Crisp 1px bright specular edge around the glass glyph
            rim = smoothstep(-1.5, -0.25, d_front) * 0.35
            fcol = (clamp(fcol[0] + rim), clamp(fcol[1] + rim), clamp(fcol[2] + rim))
            out = over(out, (fcol[0], fcol[1], fcol[2], c_f * front_opa))
    return out


# ---------------- 19 Bespoke Dribbble Frosted Glass App Icons ----------------

def icon_weather(x, y):
    bg = render_glass_base(x, y, (0.16, 0.58, 1.0), (0.32, 0.84, 1.0))
    # Glowing golden sun top-right behind cloud
    d_sun = sd_circle(x, y, 6.2, -5.2, 8.2)
    # Puffy frosted-white glass cloud in front
    d_c = min(
        sd_rbox(x, y, -1.5, 6.5, 13.5, 5.4, 5.3),
        sd_circle(x, y, -5.5, 1.8, 7.6),
        sd_circle(x, y, 3.8, 2.8, 6.4),
    )
    return glass_glyph(bg, x, y, d_c, d_sun, (1.0, 0.86, 0.20), (1.0, 0.52, 0.12), front_opa=0.88, back_glow=0.72)


def icon_settings(x, y):
    bg = render_glass_base(x, y, (0.45, 0.42, 0.98), (0.28, 0.72, 0.98))
    # Glowing inner halo ring
    d_back = sd_circle(x, y, 0.0, 0.0, 9.2)
    # Precision 8-tooth gear
    ang = math.atan2(y, x)
    r = math.hypot(x, y)
    tooth = 2.3 * clamp(math.cos(ang * 8.0) * 1.45, -1.0, 1.0)
    d_outer = r - (12.8 + tooth)
    d_hole = 5.4 - r
    d_gear = max(d_outer, d_hole)
    return glass_glyph(bg, x, y, d_gear, d_back, (0.50, 0.58, 1.0), (0.26, 0.86, 1.0), front_opa=0.90, back_glow=0.55)


def icon_clock(x, y):
    bg = render_glass_base(x, y, (0.18, 0.46, 0.98), (0.42, 0.28, 0.96))
    d_back = sd_ring(x, y, 0.0, 0.0, 14.2, 2.2)
    # Frosted dial face + crisp hands
    d_face = sd_circle(x, y, 0.0, 0.0, 13.0)
    out = glass_glyph(bg, x, y, None, d_back, (0.28, 0.82, 1.0), (0.58, 0.42, 1.0), back_glow=0.65)
    # Translucent glass clock face
    out = over(out, (0.90, 0.96, 1.0, cov(d_face, 0.9) * 0.22))
    # Hour & minute hands (frosted white)
    d_h = sd_segment(x, y, 0.0, 0.0, -5.8, -4.6, 1.45)
    d_m = sd_segment(x, y, 0.0, 0.0, 7.8, -6.2, 1.2)
    d_hands = min(d_h, d_m)
    out = glass_glyph(out, x, y, d_hands, None, front_opa=0.96)
    # Glowing orange second hand + pin
    d_sec = min(sd_segment(x, y, 0.0, 0.0, 4.2, 7.8, 0.75), sd_circle(x, y, 0.0, 0.0, 2.2))
    out = glass_glyph(out, x, y, None, d_sec, (1.0, 0.56, 0.16), (1.0, 0.34, 0.24), back_glow=0.45)
    return out


def icon_calc(x, y):
    bg = render_glass_base(x, y, (0.98, 0.58, 0.16), (0.24, 0.50, 0.92))
    # Glowing amber '=' pill bottom-right
    d_eq_tile = sd_rbox(x, y, 7.2, 7.2, 6.2, 6.2, 3.2)
    # 3 frosted glass tiles (+, -, x)
    d_tiles = min(
        sd_rbox(x, y, -7.2, -7.2, 6.0, 6.0, 3.0),
        sd_rbox(x, y, 7.2, -7.2, 6.0, 6.0, 3.0),
        sd_rbox(x, y, -7.2, 7.2, 6.0, 6.0, 3.0),
    )
    out = glass_glyph(bg, x, y, d_tiles, d_eq_tile, (1.0, 0.68, 0.16), (1.0, 0.42, 0.12), front_opa=0.34, back_glow=0.60)
    # Symbols on tiles
    d_plus = min(sd_segment(x, y, -10.0, -7.2, -4.4, -7.2, 1.05), sd_segment(x, y, -7.2, -10.0, -7.2, -4.4, 1.05))
    d_minus = sd_segment(x, y, 4.4, -7.2, 10.0, -7.2, 1.05)
    d_mul = min(sd_segment(x, y, -9.4, 5.0, -5.0, 9.4, 1.0), sd_segment(x, y, -9.4, 9.4, -5.0, 5.0, 1.0))
    d_eq = min(sd_segment(x, y, 4.6, 5.7, 9.8, 5.7, 1.0), sd_segment(x, y, 4.6, 8.7, 9.8, 8.7, 1.0))
    return glass_glyph(out, x, y, min(d_plus, d_minus, d_mul, d_eq), None, front_opa=0.96)


def icon_notes(x, y):
    bg = render_glass_base(x, y, (1.0, 0.78, 0.18), (1.0, 0.52, 0.12))
    # Glowing golden header bar behind top of note
    d_hdr = sd_rbox(x, y, 0.0, -9.5, 13.0, 4.6, 3.0)
    # Frosted glass note sheet
    d_sheet = sd_rbox(x, y, 0.0, 2.5, 13.0, 11.8, 3.6)
    out = glass_glyph(bg, x, y, d_sheet, d_hdr, (1.0, 0.84, 0.18), (1.0, 0.58, 0.10), front_opa=0.72, back_glow=0.62)
    # Crisp lines on note
    d_lines = min(
        sd_segment(x, y, -7.5, -1.5, 7.5, -1.5, 1.1),
        sd_segment(x, y, -7.5, 3.5, 7.5, 3.5, 1.1),
        sd_segment(x, y, -7.5, 8.5, 3.5, 8.5, 1.1),
    )
    return glass_glyph(out, x, y, d_lines, None, front_opa=0.92, tint_front=(0.82, 0.90, 1.0))


def icon_calendar(x, y):
    bg = render_glass_base(x, y, (1.0, 0.28, 0.36), (1.0, 0.54, 0.38))
    # Glowing coral-red header bar
    d_hdr = sd_rbox(x, y, 0.0, -8.5, 13.5, 5.2, 3.2)
    # Frosted white calendar body
    d_body = sd_rbox(x, y, 0.0, 3.2, 13.5, 11.2, 3.8)
    out = glass_glyph(bg, x, y, d_body, d_hdr, (1.0, 0.32, 0.34), (1.0, 0.20, 0.48), front_opa=0.78, back_glow=0.65)
    # Binder pins + date dots
    d_pins = min(sd_segment(x, y, -6.5, -15.5, -6.5, -11.0, 1.4), sd_segment(x, y, 6.5, -15.5, 6.5, -11.0, 1.4))
    d_dots = min(
        sd_circle(x, y, -6.5, 0.2, 1.9), sd_circle(x, y, 0.0, 0.2, 1.9), sd_circle(x, y, 6.5, 0.2, 1.9),
        sd_circle(x, y, -6.5, 7.0, 1.9), sd_circle(x, y, 0.0, 7.0, 1.9),
    )
    out = glass_glyph(out, x, y, min(d_pins, d_dots), None, front_opa=0.95)
    # Highlighted today dot
    d_today = sd_circle(x, y, 6.5, 7.0, 2.3)
    return glass_glyph(out, x, y, None, d_today, (1.0, 0.30, 0.34), (1.0, 0.56, 0.26), back_glow=0.45)


def icon_reminders(x, y):
    bg = render_glass_base(x, y, (0.10, 0.82, 0.56), (0.12, 0.64, 0.98))
    # Crisp glowing emerald/cyan check bullets on left
    d_c = min(sd_circle(x, y, -9.2, -8.2, 3.3), sd_circle(x, y, -9.2, 0.4, 3.3), sd_circle(x, y, -9.2, 9.0, 3.3))
    # Frosted glass list bars on right
    d_b = min(
        sd_rbox(x, y, 4.4, -8.2, 8.2, 2.2, 2.0),
        sd_rbox(x, y, 4.4, 0.4, 8.2, 2.2, 2.0),
        sd_rbox(x, y, 2.6, 9.0, 6.4, 2.2, 2.0),
    )
    out = glass_glyph(bg, x, y, d_b, d_c, (0.18, 0.98, 0.62), (0.20, 0.86, 1.0), front_opa=0.92, back_glow=0.58)
    # Crisp white inner dots inside bullets for legibility
    d_in = min(sd_circle(x, y, -9.2, -8.2, 1.3), sd_circle(x, y, -9.2, 0.4, 1.3), sd_circle(x, y, -9.2, 9.0, 1.3))
    return glass_glyph(out, x, y, d_in, None, front_opa=0.95)


def icon_sketch(x, y):
    bg = render_glass_base(x, y, (0.94, 0.26, 0.72), (0.52, 0.30, 1.0))
    # Glowing magenta-cyan wave stroke
    d_wave = min(
        sd_segment(x, y, -12.0, 9.5, -3.5, 4.5, 2.8),
        sd_segment(x, y, -3.5, 4.5, 4.5, 10.0, 2.8),
        sd_segment(x, y, 4.5, 10.0, 12.0, 6.5, 2.6),
    )
    # Sleek frosted stylus pen angled 45 deg
    rx, ry = sd_rot(x, y, 1.5, -2.5, -42.0)
    d_pen = min(
        sd_rbox(rx, ry, 2.5, 0.0, 11.0, 3.1, 2.2),
        sd_triangle(rx, ry, (-8.5, -2.8), (-8.5, 2.8), (-14.5, 0.0)),
    )
    return glass_glyph(bg, x, y, d_pen, d_wave, (1.0, 0.36, 0.76), (0.36, 0.88, 1.0), front_opa=0.92, back_glow=0.65)


def icon_flashlight(x, y):
    bg = render_glass_base(x, y, (1.0, 0.74, 0.16), (0.98, 0.44, 0.18))
    # Glowing golden beam cone shooting upward
    d_beam = sd_triangle(x, y, (-4.5, -3.0), (4.5, -3.0), (-12.5, -17.5))
    d_beam = min(d_beam, sd_triangle(x, y, (4.5, -3.0), (12.5, -17.5), (-12.5, -17.5)))
    # Frosted torch body
    d_body = min(
        sd_rbox(x, y, 0.0, 6.8, 4.2, 9.2, 2.6),
        sd_rbox(x, y, 0.0, -2.2, 6.8, 3.0, 2.0),
    )
    out = glass_glyph(bg, x, y, d_body, d_beam, (1.0, 0.90, 0.32), (1.0, 0.62, 0.14), front_opa=0.92, back_glow=0.72)
    # Power dot on handle
    d_btn = sd_circle(x, y, 0.0, 5.5, 1.6)
    return glass_glyph(out, x, y, None, d_btn, (1.0, 0.78, 0.22), (1.0, 0.50, 0.15), back_glow=0.35)


def icon_converter(x, y):
    bg = render_glass_base(x, y, (0.14, 0.68, 1.0), (0.24, 0.92, 0.78))
    # Glowing circular crystal backdrop
    d_back = sd_circle(x, y, 0.0, 0.0, 12.5)
    # Two opposing frosted arrows
    d_top = min(
        sd_segment(x, y, -10.0, -5.0, 8.5, -5.0, 1.9),
        sd_segment(x, y, 4.0, -9.8, 9.2, -5.0, 1.8),
        sd_segment(x, y, 4.0, -0.2, 9.2, -5.0, 1.8),
    )
    d_bot = min(
        sd_segment(x, y, -8.5, 5.5, 10.0, 5.5, 1.9),
        sd_segment(x, y, -4.0, 0.7, -9.2, 5.5, 1.8),
        sd_segment(x, y, -4.0, 10.3, -9.2, 5.5, 1.8),
    )
    return glass_glyph(bg, x, y, min(d_top, d_bot), d_back, (0.14, 0.78, 1.0), (0.20, 0.95, 0.74), front_opa=0.94, back_glow=0.55)


def icon_currency(x, y):
    bg = render_glass_base(x, y, (0.10, 0.80, 0.46), (0.16, 0.92, 0.74))
    # Glowing emerald coin behind
    d_coin = sd_circle(x, y, 0.0, 0.0, 13.5)
    # Crisp frosted '$' sign
    d_bar = sd_segment(x, y, 0.0, -11.5, 0.0, 11.5, 1.55)
    d_s1 = sd_ring(x, y, 0.0, -3.6, 4.6, 1.65)
    if x > 1.0 and y < -3.6:
        d_s1 = max(d_s1, x - 3.6)
    if x > 0.0 and y > -3.6:
        d_s1 = 10.0
    d_s2 = sd_ring(x, y, 0.0, 4.0, 4.6, 1.65)
    if x < 0.0 and y < 4.0:
        d_s2 = 10.0
    # Clean stylized S using smooth segments
    d_s = min(
        sd_segment(x, y, 4.8, -7.2, -2.6, -7.2, 1.65),
        sd_segment(x, y, -2.6, -7.2, -5.0, -3.8, 1.65),
        sd_segment(x, y, -5.0, -3.8, -2.2, -0.5, 1.65),
        sd_segment(x, y, -2.2, -0.5, 2.6, 0.6, 1.65),
        sd_segment(x, y, 2.6, 0.6, 5.2, 4.0, 1.65),
        sd_segment(x, y, 5.2, 4.0, 2.4, 7.4, 1.65),
        sd_segment(x, y, 2.4, 7.4, -5.0, 7.4, 1.65),
    )
    return glass_glyph(bg, x, y, min(d_bar, d_s), d_coin, (0.14, 0.88, 0.50), (0.34, 0.98, 0.72), front_opa=0.95, back_glow=0.62)


def icon_system(x, y):
    bg = render_glass_base(x, y, (0.10, 0.76, 0.96), (0.36, 0.42, 1.0))
    # Microchip pins + glowing core
    d_core = sd_rbox(x, y, 0.0, 0.0, 9.5, 9.5, 3.2)
    d_pins = min(
        sd_segment(x, y, -5.0, -14.5, -5.0, -10.5, 1.2), sd_segment(x, y, 0.0, -14.5, 0.0, -10.5, 1.2), sd_segment(x, y, 5.0, -14.5, 5.0, -10.5, 1.2),
        sd_segment(x, y, -5.0, 10.5, -5.0, 14.5, 1.2), sd_segment(x, y, 0.0, 10.5, 0.0, 14.5, 1.2), sd_segment(x, y, 5.0, 10.5, 5.0, 14.5, 1.2),
        sd_segment(x, y, -14.5, -5.0, -10.5, -5.0, 1.2), sd_segment(x, y, -14.5, 0.0, -10.5, 0.0, 1.2), sd_segment(x, y, -14.5, 5.0, -10.5, 5.0, 1.2),
        sd_segment(x, y, 10.5, -5.0, 14.5, -5.0, 1.2), sd_segment(x, y, 10.5, 0.0, 14.5, 0.0, 1.2), sd_segment(x, y, 10.5, 5.0, 14.5, 5.0, 1.2),
    )
    out = glass_glyph(bg, x, y, d_pins, d_core, (0.14, 0.80, 1.0), (0.44, 0.46, 1.0), front_opa=0.85, back_glow=0.62)
    # Frosted outer chip frame + pulse waveform inside
    d_frame = max(sd_rbox(x, y, 0.0, 0.0, 11.2, 11.2, 3.6), -sd_rbox(x, y, 0.0, 0.0, 8.6, 8.6, 2.2))
    d_pulse = min(
        sd_segment(x, y, -6.5, 0.5, -3.2, 0.5, 1.1),
        sd_segment(x, y, -3.2, 0.5, -1.0, -5.2, 1.1),
        sd_segment(x, y, -1.0, -5.2, 1.5, 5.0, 1.1),
        sd_segment(x, y, 1.5, 5.0, 3.5, 0.5, 1.1),
        sd_segment(x, y, 3.5, 0.5, 6.5, 0.5, 1.1),
    )
    return glass_glyph(out, x, y, min(d_frame, d_pulse), None, front_opa=0.95)


def icon_files(x, y):
    bg = render_glass_base(x, y, (0.12, 0.56, 1.0), (0.20, 0.84, 1.0))
    # Signature Dribbble two-plate frosted glass folder!
    # Vibrant blue back plate + folder tab
    d_back = min(
        sd_rbox(x, y, 0.0, -2.0, 14.2, 10.5, 3.8),
        sd_rbox(x, y, -6.2, -10.5, 7.6, 4.2, 2.8),
    )
    # Front frosted-white translucent pocket slightly lower
    d_front = sd_rbox(x, y, 0.0, 4.2, 14.8, 9.2, 4.0)
    return glass_glyph(bg, x, y, d_front, d_back, (0.14, 0.60, 1.0), (0.26, 0.88, 1.0), front_opa=0.78, back_glow=0.65)


def icon_music(x, y):
    bg = render_glass_base(x, y, (1.0, 0.22, 0.52), (0.72, 0.28, 1.0))
    # Glowing pink-violet sound aura
    d_back = sd_circle(x, y, 1.0, 1.0, 13.0)
    # Double beamed eighth-note in crisp frosted white
    d_note = min(
        sd_circle(x, y, -6.5, 8.2, 3.8),
        sd_circle(x, y, 6.2, 5.8, 3.8),
        sd_segment(x, y, -3.5, 7.5, -3.5, -9.0, 1.65),
        sd_segment(x, y, 9.2, 5.0, 9.2, -11.8, 1.65),
        sd_segment(x, y, -3.5, -9.0, 9.2, -11.8, 2.4),
    )
    return glass_glyph(bg, x, y, d_note, d_back, (1.0, 0.24, 0.54), (0.78, 0.34, 1.0), front_opa=0.95, back_glow=0.68)


def icon_photos(x, y):
    bg = render_glass_base(x, y, (0.98, 0.48, 0.32), (0.32, 0.68, 1.0))
    # Frosted outer photo frame
    d_frame = sd_rbox(x, y, 0.0, 0.0, 14.5, 12.2, 4.2)
    out = glass_glyph(bg, x, y, None, d_frame, (0.28, 0.66, 1.0), (0.98, 0.46, 0.66), back_glow=0.55)
    # Glowing sun inside top-left
    d_sun = sd_circle(x, y, -5.8, -4.5, 3.4)
    out = glass_glyph(out, x, y, None, d_sun, (1.0, 0.88, 0.26), (1.0, 0.58, 0.18), back_glow=0.55)
    # Frosted-white mountain peaks clipped inside frame
    d_m1 = sd_triangle(x, y, (-13.5, 11.5), (-2.0, -2.5), (8.5, 11.5))
    d_m2 = sd_triangle(x, y, (-1.0, 11.5), (6.5, 1.0), (14.0, 11.5))
    d_peaks = max(min(d_m1, d_m2), d_frame + 1.2)
    return glass_glyph(out, x, y, d_peaks, None, front_opa=0.88)


def icon_youtube(x, y):
    bg = render_glass_base(x, y, (1.0, 0.18, 0.24), (0.92, 0.12, 0.42))
    # Glowing ruby-red glass rounded cushion
    d_pill = sd_rbox(x, y, 0.0, 0.0, 15.2, 10.8, 5.2)
    # Crisp frosted-white play triangle
    d_play = sd_triangle(x, y, (-4.0, -5.6), (-4.0, 5.6), (6.8, 0.0))
    return glass_glyph(bg, x, y, d_play, d_pill, (1.0, 0.18, 0.22), (0.96, 0.12, 0.42), front_opa=0.96, back_glow=0.70)


def icon_assistant(x, y):
    bg = render_glass_base(x, y, (0.34, 0.56, 1.0), (0.86, 0.34, 1.0))
    # Liquid Aurora AI Sphere + Gemini frosted 4-point crystal star
    d_orb = sd_circle(x, y, 0.0, 0.0, 13.8)
    d_star = min(
        sd_star4(x, y, -1.5, 0.8, 12.2, 0.32),
        sd_star4(x, y, 9.2, -8.5, 5.4, 0.36),
    )
    return glass_glyph(bg, x, y, d_star, d_orb, (0.24, 0.84, 1.0), (0.86, 0.36, 1.0), front_opa=0.96, back_glow=0.75)


def icon_map(x, y):
    bg = render_glass_base(x, y, (0.10, 0.84, 0.62), (0.12, 0.54, 1.0))
    # Glowing mint-emerald road card & route ribbon behind pin
    d_road = min(
        sd_segment(x, y, -13.5, 11.5, -3.0, 4.5, 3.0),
        sd_segment(x, y, -3.0, 4.5, 13.0, 10.5, 3.0),
    )
    # Frosted glass map pin (teardrop + luminous red-coral center dot)
    d_pin = min(
        sd_circle(x, y, 0.0, -5.0, 8.8),
        sd_triangle(x, y, (-8.0, -2.2), (8.0, -2.2), (0.0, 10.8)),
    )
    out = glass_glyph(bg, x, y, d_pin, d_road, (0.12, 0.96, 0.58), (0.16, 0.80, 1.0), front_opa=0.92, back_glow=0.68)
    d_dot = sd_circle(x, y, 0.0, -5.0, 3.5)
    return glass_glyph(out, x, y, None, d_dot, (1.0, 0.28, 0.36), (1.0, 0.48, 0.28), back_glow=0.45)


def icon_cleaner(x, y):
    bg = render_glass_base(x, y, (0.12, 0.90, 0.74), (0.20, 0.62, 1.0))
    # Distinct Dribbble frosted-glass broom/sweep icon + crystal mint sparkle
    # Glowing aqua sweep wave under the brush
    d_wave = sd_rbox(x, y, 0.0, 11.5, 13.0, 2.8, 2.6)
    # Angled frosted broom handle + fanned brush head
    rx, ry = sd_rot(x, y, 0.0, 1.0, -28.0)
    d_handle = sd_segment(rx, ry, 0.0, -14.5, 0.0, -1.5, 2.1)
    d_head = min(
        sd_rbox(rx, ry, 0.0, 4.5, 7.6, 5.2, 2.8),
        sd_rbox(rx, ry, 0.0, -0.5, 5.4, 2.0, 1.6),
    )
    out = glass_glyph(bg, x, y, min(d_handle, d_head), d_wave, (0.12, 0.96, 0.76), (0.20, 0.78, 1.0), front_opa=0.92, back_glow=0.68)
    # Small crisp crystal sparkle top-right
    d_sp = sd_star4(x, y, 9.5, -9.0, 5.5, 0.36)
    return glass_glyph(out, x, y, d_sp, None, front_opa=0.96)


ICONS = [
    ("settings", icon_settings),
    ("clock", icon_clock),
    ("calc", icon_calc),
    ("weather", icon_weather),
    ("notes", icon_notes),
    ("calendar", icon_calendar),
    ("reminders", icon_reminders),
    ("sketch", icon_sketch),
    ("flashlight", icon_flashlight),
    ("converter", icon_converter),
    ("currency", icon_currency),
    ("system", icon_system),
    ("files", icon_files),
    ("music", icon_music),
    ("photos", icon_photos),
    ("youtube", icon_youtube),
    ("assistant", icon_assistant),
    ("map", icon_map),
    ("cleaner", icon_cleaner),
]


def render_icon_rgba(fn):
    """Render 56x56 icon with 2x2 supersampling."""
    offs = (-0.25, 0.25)
    rgba = []
    for py in range(SZ):
        row = []
        for px in range(SZ):
            sr = sg = sb = sa = 0.0
            for oy in offs:
                for ox in offs:
                    r, g, b, a = fn(px + 0.5 + ox - HALF, py + 0.5 + oy - HALF)
                    sr += r * a
                    sg += g * a
                    sb += b * a
                    sa += a
            sa *= 0.25
            if sa > 1e-6:
                sr = clamp(sr * 0.25 / sa)
                sg = clamp(sg * 0.25 / sa)
                sb = clamp(sb * 0.25 / sa)
            else:
                sr = sg = sb = 0.0
            row.append((sr, sg, sb, clamp(sa)))
        rgba.append(row)
    return rgba


def encode_rgb565a8(rgba):
    """Encode 56x56 RGBA to LVGL 9 LV_COLOR_FORMAT_RGB565A8 with Bayer 4x4 dithering."""
    rgb_bytes = bytearray(SZ * SZ * 2)
    alpha_bytes = bytearray(SZ * SZ)
    for y in range(SZ):
        for x in range(SZ):
            r, g, b, a = rgba[y][x]
            d = BAYER4[y & 3][x & 3]
            ri = min(255, int(r * 255.0 + 0.5) + (d >> 1))
            gi = min(255, int(g * 255.0 + 0.5) + (d >> 2))
            bi = min(255, int(b * 255.0 + 0.5) + (d >> 1))
            ai = min(255, max(0, int(a * 255.0 + 0.5)))
            px565 = ((ri >> 3) << 11) | ((gi >> 2) << 5) | (bi >> 3)
            idx = y * SZ + x
            rgb_bytes[idx * 2] = px565 & 0xFF
            rgb_bytes[idx * 2 + 1] = (px565 >> 8) & 0xFF
            alpha_bytes[idx] = ai
    return bytes(rgb_bytes) + bytes(alpha_bytes)


def write_png(path, w, h, rgb_rows):
    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    raw = bytearray()
    for row in rgb_rows:
        raw.append(0)
        raw.extend(row)
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(bytes(raw), 6)) + chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(png)


def aurora_bg_px(x, y, w, h):
    """Same Aurora Liquid Glass wallpaper math as ui/theme.c for accurate preview."""
    grad = ((0x1B, 0x2A, 0x6B), (0x6A, 0x3F, 0xB5), (0xC2, 0x50, 0x7A))
    blobs = (
        (18 * w / 240, 205 * h / 320, (165 * w / 240) ** 2, 0x38, 0xD0, 0xF0, 150),
        (222 * w / 240, 48 * h / 320, (150 * w / 240) ** 2, 0xFF, 0x6E, 0xC7, 140),
        (196 * w / 240, 300 * h / 320, (135 * w / 240) ** 2, 0xFF, 0x9F, 0x45, 150),
    )
    t = clamp((x * w + y * h) / (w * w + h * h))
    if t < 0.5:
        u = t * 2.0
        r, g, b = [mix(grad[0][i], grad[1][i], u) for i in range(3)]
    else:
        u = (t - 0.5) * 2.0
        r, g, b = [mix(grad[1][i], grad[2][i], u) for i in range(3)]
    for cx, cy, r2, br, bg_, bb, st in blobs:
        d2 = (x - cx) ** 2 + (y - cy) ** 2
        if d2 < r2:
            q = 1.0 - d2 / r2
            a = q * q * (st / 256.0)
            r += (br - r) * a
            g += (bg_ - g) * a
            b += (bb - b) * a
    return (clamp(r / 255.0), clamp(g / 255.0), clamp(b / 255.0))


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    h_path = os.path.join(root, "main", "ui", "glass_icons.h")
    c_path = os.path.join(root, "main", "ui", "glass_icons.c")

    rendered = []
    for name, fn in ICONS:
        rgba = render_icon_rgba(fn)
        blob = encode_rgb565a8(rgba)
        rendered.append((name, rgba, blob))
        print(f"rendered {name:12s} ({len(blob)} B)")

    # Write main/ui/glass_icons.h
    with open(h_path, "w", encoding="utf-8", newline="\n") as f:
        f.write("// SMARTPHONEMINI - Dribbble Frosted Glass (Glassmorphism) App Icons (56x56 RGB565A8)\n")
        f.write("// Auto-generated by tools/gen_glass_icons.py\n")
        f.write("#pragma once\n\n")
        f.write("#include \"lvgl.h\"\n\n")
        for name, _, _ in rendered:
            f.write(f"extern const lv_image_dsc_t glass_ico_{name};\n")

    # Write main/ui/glass_icons.c
    with open(c_path, "w", encoding="utf-8", newline="\n") as f:
        f.write("// SMARTPHONEMINI - Dribbble Frosted Glass (Glassmorphism) App Icons (56x56 RGB565A8)\n")
        f.write("// Auto-generated by tools/gen_glass_icons.py - stored in Flash .rodata (0 B SRAM)\n")
        f.write("#include \"ui/glass_icons.h\"\n\n")
        for name, _, blob in rendered:
            f.write(f"static const uint8_t k_glass_{name}[{len(blob)}] = {{\n")
            for i in range(0, len(blob), 16):
                chunk = ", ".join(f"0x{b:02X}" for b in blob[i : i + 16])
                f.write(f"    {chunk},\n")
            f.write("};\n\n")
            f.write(f"const lv_image_dsc_t glass_ico_{name} = {{\n")
            f.write("    .header = {\n")
            f.write("        .magic = LV_IMAGE_HEADER_MAGIC,\n")
            f.write("        .cf = LV_COLOR_FORMAT_RGB565A8,\n")
            f.write(f"        .w = {SZ},\n")
            f.write(f"        .h = {SZ},\n")
            f.write(f"        .stride = {SZ * 2},\n")
            f.write("    },\n")
            f.write(f"    .data_size = sizeof(k_glass_{name}),\n")
            f.write(f"    .data = k_glass_{name},\n")
            f.write("};\n\n")

    # Render a 2x-upscaled visual preview sheet composited on Aurora Liquid Glass wallpaper
    cols = 5
    rows_n = (len(rendered) + cols - 1) // cols
    cell = 78
    pad = 16
    pw = cols * cell + pad * 2
    ph = rows_n * cell + pad * 2
    canvas = [[aurora_bg_px(x, y, pw, ph) for x in range(pw)] for y in range(ph)]

    for idx, (name, rgba, _) in enumerate(rendered):
        col = idx % cols
        row = idx // cols
        x0 = pad + col * cell + (cell - SZ) // 2
        y0 = pad + row * cell + (cell - SZ) // 2
        for iy in range(SZ):
            for ix in range(SZ):
                r, g, b, a = rgba[iy][ix]
                br, bg_, bb = canvas[y0 + iy][x0 + ix]
                canvas[y0 + iy][x0 + ix] = (
                    mix(br, r, a),
                    mix(bg_, g, a),
                    mix(bb, b, a),
                )

    # Upscale 2x nearest for crisp inspection
    out_rows = []
    for y in range(ph):
        line = bytearray()
        for x in range(pw):
            r, g, b = canvas[y][x]
            px = bytes((int(clamp(r) * 255), int(clamp(g) * 255), int(clamp(b) * 255)))
            line.extend(px)
            line.extend(px)
        out_rows.append(bytes(line))
        out_rows.append(bytes(line))

    prev_path = os.path.join(root, "tools", "glass_icons_preview.png")
    write_png(prev_path, pw * 2, ph * 2, out_rows)
    print(f"Wrote {h_path}, {c_path}, and preview {prev_path}")


if __name__ == "__main__":
    main()
