# loading_screens.py SRC_DIR OUT_DIR [DEBUG_DIR] -- a player's own loading screen pictures ->
# PNGs for the port's data/loading_screens/ (+ list.txt, see src/loading_screen.cpp). Removes the
# game's spinning-donut icon (the game draws its own), fits each picture to the 16:9 part the game
# shows (2869x1614, centred in 3945x1614) and extends the sides for wider screens.
# Needs Pillow, numpy and opencv-python. The pictures stay on the player's PC.
import os, sys, json
import numpy as np, cv2
from PIL import Image

SRC, OUT = sys.argv[1], sys.argv[2]
DEBUG = len(sys.argv) > 3 and sys.argv[3]

# start, end ("-" = the regular screen from then on), file, note ("est" = my estimate)
TABLE = """
2012-03-01 -          First_Splash_Screen.jpg                         first regular screen
2013-03-01 -          Second_Splash_Screen.jpg                        est
2015-08-01 -          Current_Splash_Screen.png                       est
2018-01-01 -          Taps_Splashscreen.png                           est (the game's own art)
2012-10-15 2012-11-08 Threehouse_Of_Horror_XXIII_Splash_Screen.jpg    est Halloween 2012
2012-12-06 2013-01-07 Christmas_2012_Splash_Screen.png                est
2013-02-05 2013-02-20 Valentines.png                                  est Valentine's 2013
2013-05-07 2013-05-21 Whacking_Day_Splash_Screen.jpg                  est
2013-06-13 2013-07-03 squidport.webp                                  est Squidport (Waterfront)
2013-10-10 2013-11-07 Threehouse_Of_Horror_XXIV_Splash_Screen.jpg     est Halloween 2013
2013-12-05 2014-01-07 Christmas_2013_Splash_Screen.png                est
2014-02-05 2014-02-25 Valentine's_Day_2014_Splash_Screen.jpg          est
2014-04-08 2014-04-29 Easter_Splash_Screen.png                        est Easter 2014
2014-06-03 2014-06-24 Stonecutters.png                                scripts' date
2014-07-01 2014-07-22 Krustyland_Expansion_Splash_Screen.png          est Krustyland 2
2014-08-26 2014-10-08 Clash_Of_Clones_Splash_Screen.png               est (4.10 Medieval)
2014-10-09 2014-11-12 THOH_2014_loading_screen.png                    est Halloween 2014
2014-12-04 2015-01-06 Christmas_2014_splash.png                       est
2015-03-24 2015-04-14 Superheroes_Splash_Screen.png                   scripts' start
2015-04-14 2015-05-26 Terwilligers_Event_Splash_Screen.png            est
2015-06-09 2015-07-07 Tap_Ball_Splash_Screen.png                      est (4.15 SoccerCup2015)
2015-08-04 2015-09-01 Monorail_update_Artwork.png                     est
2015-10-06 2015-11-10 Treehouse_Of_Horror_XXVI_Splash_Screen.png      est
2015-11-24 2015-12-03 This_Thanksgiving's_Gone_to_the_Birds!_SplashScreen.png est
2015-12-06 2015-12-18 Winter_2015_Splash_Screen.png                   scripts' dates (XMASSixteen)
2015-12-18 2016-01-05 Winter_2015_Act_Maggie_Splash_Screen.png        scripts' act two
2016-02-23 2016-03-29 Burns'_Casino_Splashscreen.png                  est (4.19 Casino)
2016-04-19 2016-05-30 Wild_West_Splash_Screen.png                     version 4.20's date
2016-06-14 2016-07-26 Superheroes_2016_Splash_Screen.png              version 4.21's date
2016-08-16 2016-09-13 SciFi_Splashscreen.png                          scripts' start
2016-10-04 2016-11-08 Treehouse_of_Horror_XXVII_Splash_Screen.png     est
2016-12-05 2017-01-03 Winter_2016_Splash_Screen.png                   est Christmas 2016
2017-01-31 2017-03-07 Destination_Springfield_Splash_Screen.png       scripts (AroundTheWorld)
2017-04-05 2017-05-09 Secret_Agents_Splash_Screen.png                 est
2017-05-10 2017-07-05 Time_Traveling_Toaster_Splash_Screen.png        scripts
2017-08-09 2017-09-12 Homerpalooza_Splash_Screen.png                  est (4.28 Music)
2017-10-03 2017-11-07 THOH28_SplashScreen.jpg                         est
2017-11-29 2018-01-02 The_Invasion_Before_Christmas_Splash_Screen.jpg est Christmas 2017
2018-01-23 2018-03-06 Bart_Royale_Splash_Screen.png                   scripts' start (Homergeddon)
2018-03-21 2018-05-09 The_Springfield_Jobs_Splash_Screen.png          scripts
2018-05-30 2018-07-10 Itchy_&_Scratchy_Land_Splash_Screen.png         est (ThemePark2018)
2018-08-01 2018-09-11 Moe's_Ark_Splash_Screen.png                     est
2018-10-03 2018-11-06 Treehouse_of_Horror_XXIX_Splash_Screen.png      est
2018-12-05 2019-01-02 A_Simpsons_Christmas_Special_Splash_Screen.png  scripts (XMAS2018)
2019-01-23 2019-02-19 Love,_Springfieldian_Style_Splash_Screen.png    scripts (Valentines2019)
2019-06-12 2019-07-10 Game_of_Games_splash_screen.png                 scripts
2019-08-07 2019-09-04 Simpsons_Babies_splash_screen.png               scripts
2019-10-23 2019-11-20 Treehouse_of_Horror_XXX_splash_screen.png       scripts
2019-11-20 2019-12-04 All_American_Auction_splash_screen.png          scripts
2019-12-11 2020-01-08 Abe's_in_Toyland_splash_screen.png              scripts
2020-02-05 2020-03-12 Black_History_splash_screen.png                 scripts
2020-04-08 2020-05-13 Simpsons_Wrestling_Splash_Screen.png            scripts
2020-08-12 2020-09-16 The_Van_Houtens_Splash_Screen.png               scripts
2020-10-14 2020-11-18 Treehouse_of_Horror_XXXI_Splash_Screen.png      scripts
2020-12-09 2021-01-13 Clash_of_Creeds_Christmas_Royale_Splash_Screen.png scripts (XMAS2020)
2021-02-03 2021-03-10 Love_and_War_Splash_Screen.png                  scripts
2021-04-07 2021-05-12 Rise_of_the_Robots_Splash_Screen.png            scripts
2021-06-09 2021-07-14 Springfield_Enlightened_Splash_Screen.png       scripts
2021-08-04 2021-09-08 Into_the_Simpsonsverse_Splash_Screen.png        scripts
2021-10-06 2021-11-10 Treehouse_of_Horror_XXXII_Splash_Screen.png     scripts
2021-11-17 2021-12-01 Northward_Bound_Splash_Screen.png               scripts
2021-12-08 2022-01-12 Holiday_Whodunnit_Splash_Screen.png             scripts (XMAS2021)
2022-02-09 2022-03-16 Cirque_du_Springfield_Splash_Screen.png         scripts
2022-04-13 2022-05-18 Hell_on_Wheels_Splash_Screen.png                scripts
2022-06-15 2022-07-20 Dog_Days_Splash_Screen.png                      scripts
2022-08-10 2022-09-14 Showbiz_Showdown_Splash_Screen.png              scripts
2022-10-12 2022-11-16 Treehouse_of_Horror_XXXIII_Splash_Screen.png    scripts
2022-12-07 2023-01-11 A_Christmas_Peril_Splash_Screen.png             scripts (XMAS2022)
2023-02-08 2023-03-15 A_Warmfyre_Welcome_Splash_Screen.png            scripts
2023-04-12 2023-05-17 Heaven_Won't_Wait_Splash_Screen.png             scripts
2023-06-07 2023-07-12 Fore!_Splash_Screen.png                         scripts
2023-08-02 2023-09-06 Mirror_Mayhem_Splash_Screen.png                 scripts
2023-10-04 2023-11-15 Treehouse_of_Horror_XXXIV_Splash_Screen.png     scripts
2023-12-06 2024-01-10 Snow_Place_Like_the_Woods_Splash_Screen.png     scripts (XMAS2023)
2024-02-07 2024-03-13 Fears_of_a_Clown_Splash_Screen.png              scripts
2024-04-10 2024-05-15 The_Simpsanos_Splash_Screen.png                 scripts
2024-06-05 2024-07-17 Summer_of_Our_Discontent_Splash_Screen.png      scripts
2024-08-07 2024-09-18 A_Bart_Future_Splash_Screen.png                 scripts
"""

CANVAS_W, CANVAS_H, VIS_W = 3945, 1614, 2869
NO_SPINNER = {"Secret_Agents_Splash_Screen.png", "Treehouse_of_Horror_XXXI_Splash_Screen.png"}

def find_donut(rgb):
    """the spinner donut in the lower-right part: (x0, y0, x1, y1) or None"""
    h, w = rgb.shape[:2]
    rx, ry = int(w * 0.70), int(h * 0.58)
    reg = rgb[ry:, rx:]
    hsv = cv2.cvtColor(reg, cv2.COLOR_RGB2HSV)
    # pink frosting (OpenCV hue 0-180)
    pink = (((hsv[..., 0] >= 150) | (hsv[..., 0] <= 3)) & (hsv[..., 1] >= 80) & (hsv[..., 2] >= 140)).astype(np.uint8)
    pink = cv2.morphologyEx(pink, cv2.MORPH_CLOSE, np.ones((3, 3), np.uint8))
    n, lab, st, cen = cv2.connectedComponentsWithStats(pink)
    best = None
    for i in range(1, n):
        x, y, bw, bh, area = st[i]
        at_edge = ry + y + bh >= h - 2                   # cut off by the bottom of the picture
        if bw < w * 0.025 or bw > w * 0.16: continue
        if not (0.7 < bw / max(bh, 1) < 1.4) and not (at_edge and bh > bw * 0.5): continue
        fill = area / float(bw * bh)
        if not (0.2 < fill < 0.8): continue
        cy, cx = y + min(bh, bw) // 2, x + bw // 2
        # the spinner always sits at the same spot: ~91% across, ~89% down
        if not (0.86 <= (rx + cx) / w <= 0.95 and 0.84 <= (ry + y + bw / 2) / h <= 0.97): continue
        if best is None or area > best[4]: best = (x, y, bw, bh, area)
    if not best: return None
    x, y, bw, bh, _ = best
    bh = bw                                            # round (also when cut off at the bottom)
    # the frosting covers most of it; the dough ring and the bite stick out a bit
    m = int(max(bw, bh) * 0.16)
    return (rx + x - m, ry + y - m, rx + x + bw + m, ry + y + bh + m)

def remove_donut(rgb):
    box = find_donut(rgb)
    if not box: return rgb, None
    x0, y0, x1, y1 = box
    mask = np.zeros(rgb.shape[:2], np.uint8)
    cv2.ellipse(mask, ((x0 + x1) // 2, (y0 + y1) // 2), ((x1 - x0) // 2, (y1 - y0) // 2), 0, 0, 360, 255, -1)
    out = cv2.inpaint(np.ascontiguousarray(rgb[..., ::-1]), mask, max(3, (x1 - x0) // 10), cv2.INPAINT_TELEA)[..., ::-1]
    return np.ascontiguousarray(out), box

def to_16_9(rgb):
    h, w = rgb.shape[:2]
    if w / h > 16 / 9:                       # wider: the centre (as the game shows these)
        tw = int(round(h * 16 / 9)); x = (w - tw) // 2
        return rgb[:, x:x + tw]
    th = int(round(w * 9 / 16)); y = int((h - th) * 0.3)   # taller (iPad shots): keep the title at the top
    return rgb[y:y + th]

def canvas(rgb):
    vis = cv2.resize(rgb, (VIS_W, CANVAS_H), interpolation=cv2.INTER_AREA if rgb.shape[0] > CANVAS_H else cv2.INTER_CUBIC)
    side = (CANVAS_W - VIS_W) // 2
    out = np.zeros((CANVAS_H, CANVAS_W, 3), np.uint8)
    out[:, side:side + VIS_W] = vis
    # sides (only seen on screens wider than 16:9): the edge, mirrored, blurred and darker
    l = cv2.GaussianBlur(vis[:, :side][:, ::-1], (0, 0), 25) * 0.7
    r = cv2.GaussianBlur(vis[:, -(CANVAS_W - VIS_W - side):][:, ::-1], (0, 0), 25) * 0.7
    out[:, :side] = l.astype(np.uint8)
    out[:, side + VIS_W:] = r.astype(np.uint8)
    return out

os.makedirs(OUT, exist_ok=True)
lines = ["# loading screens for the content calendar: start end(- = regular screen) file  # note",
         "# made by the preparing step from the pictures in your loading-screens folder"]
report = []
for row in TABLE.strip().splitlines():
    parts = row.split()
    start, end, fname = parts[0], parts[1], parts[2]
    note = " ".join(parts[3:])
    src = os.path.join(SRC, fname)
    if not os.path.exists(src): report.append(("MISSING", fname)); continue
    rgb = np.asarray(Image.open(src).convert("RGB"))
    # pictures without the spinner whose own pink art sits where it would be
    clean, box = (rgb, None) if fname in NO_SPINNER else remove_donut(rgb)
    out_name = os.path.splitext(fname)[0].replace("'", "").replace("!", "").replace(",", "").replace("&", "and") + ".png"
    Image.fromarray(canvas(to_16_9(clean))).save(os.path.join(OUT, out_name), optimize=False, compress_level=6)
    lines.append("%s %s %s  # %s" % (start, end, out_name, note))
    report.append((fname, rgb.shape[1], rgb.shape[0], box))
    if DEBUG and box:
        x0, y0, x1, y1 = box; pad = (x1 - x0) // 2
        a = rgb[max(0, y0 - pad):y1 + pad, max(0, x0 - pad):x1 + pad]; b = clean[max(0, y0 - pad):y1 + pad, max(0, x0 - pad):x1 + pad]
        Image.fromarray(np.concatenate([a, b], 1)).save(os.path.join(DEBUG, "donut_" + out_name))
open(os.path.join(OUT, "list.txt"), "w", newline="\n").write("\n".join(lines) + "\n")
for r in report: print(*r)
