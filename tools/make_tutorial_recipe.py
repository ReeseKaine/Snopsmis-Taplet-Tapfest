#!/usr/bin/env python3
# make_tutorial_recipe.py -- builds src/tutorial_recipe.inc for the launcher's "skip the tutorial".
#
# Input: a town recorded by the port while someone played the tutorial
# (DATA/profiles/<town>/files/pc_save/tutorial/: step-002.pb = the town's first full save,
# done.pb = the first save after the tutorial, done-currency.pb = its donuts).
# Output: what the tutorial changes, as the port's own recipe:
#   - the town's sections that the tutorial changed (quests, characters, jobs, level, ...)
#   - buildings the tutorial removed (debris) and added (houses, trees)
#   - the bonus: debris still on the open land after the tutorial ("Clean Up Springfield"
#     until it no longer appears), removed, with its rewards added (35 cash + 1 XP each,
#     donuts: 2% each, rounded)
# A new town of this port always starts the same (same objects, same ids); tutorial_skip.cpp
# checks that before it applies the recipe.
#
# Object ids differ between new towns by a fixed amount (the game hands them out from a counter
# that depends on the first start), so the recipe also lists where object ids sit in its
# sections; tutorial_skip.cpp moves them by (the new town's next id - the recorded one's).
# SCHEMA = the save format as text (field number, name, type, nested messages), made from the
# LandData.proto descriptor in the game library (local tool input, not shipped).
#
# usage: make_tutorial_recipe.py TUTORIAL_DIR SCHEMA.txt OUT.inc
import struct, sys

def rv(b, i):
    r = s = 0
    while True:
        c = b[i]; i += 1; r |= (c & 0x7f) << s; s += 7
        if c < 0x80: return r, i

def parse(b):
    i = 0; out = []
    while i < len(b):
        k, i = rv(b, i); f, w = k >> 3, k & 7
        if w == 0: v, i = rv(b, i)
        elif w == 1: v = b[i:i + 8]; i += 8
        elif w == 2: n, i = rv(b, i); v = b[i:i + n]; i += n
        elif w == 5: v = b[i:i + 4]; i += 4
        else: raise ValueError('wire %d' % w)
        out.append([f, w, v])
    return out

def wv(n):
    o = bytearray()
    if n < 0: n += 1 << 64
    while True:
        c = n & 0x7f; n >>= 7
        if n: o.append(c | 0x80)
        else: o.append(c); return bytes(o)

def build(fields):
    o = bytearray()
    for f, w, v in fields:
        o += wv(f << 3 | w)
        if w == 0: o += wv(v)
        elif w == 2: o += wv(len(v)) + v
        else: o += v
    return bytes(o)

# LandMessage fields (LandData.proto in the game library)
F_ID, F_FRIEND, F_USER, F_INNER, F_BUILDING = 1, 2, 3, 4, 7
FR_LASTPLAYED = 11                                 # FriendData
U_EXPERIENCE, U_MONEY = 4, 5                       # UserData
I_LANDBLOCKS, I_NEXTID, I_NUMBUILDINGS, I_UPDATETIME = 2, 3, 5, 17   # InnerLandData
B_HEADER, B_TYPE, B_X, B_Y = 1, 2, 5, 6            # BuildingData; EntityHeader.id = 1
DEBRIS = {1026, 1034, 1035, 1036, 1037, 1038, 1055}   # Debris_00..04, the two tutorial targets
BLOCK, GRID = 16, 64                               # land blocks: 16 tiles, 64 x 64
BLOCK_X0, BLOCK_Y0 = -48, -110                     # tile of block (0,0) (fitted on three towns)
CLEAN_MONEY, CLEAN_XP, CLEAN_DONUT_CHANCE = 35, 1, 0.02   # jobs.xml CleanupSpringfield

# fields that hold object (instance) ids; EntityHeader.id too
ID_NAMES = {'charRef', 'buildingRef', 'moveToCharRef', 'subBuildingRef', 'historyBuildingInstanceID',
            'historyCharacterInstanceID', 'nextInstanceID'}

def load_schema(p):
    msgs = {}; stack = []
    for line in open(p):
        ind = len(line) - len(line.lstrip()); t = line.split()
        if not t: continue
        while stack and stack[-1][0] >= ind: stack.pop()
        if t[0] == 'message':
            stack.append((ind, t[1])); msgs['.'.join(x[1] for x in stack)] = {}
        else:
            cur = '.'.join(x[1] for x in stack)
            msgs[cur][int(t[0])] = (t[1], t[2], t[-1] if t[-1].startswith('.') else '')
    return msgs

def resolve(msgs, tn, ctx):
    n = tn.lstrip('.')
    if n.startswith('Data.'): n = n[5:]
    if n in msgs: return n
    parts = ctx.split('.')
    while parts:
        c = '.'.join(parts + [n])
        if c in msgs: return c
        parts.pop()
    return None

def id_paths(msgs, fields):
    ids, subs = set(), set()
    def walk(m, path, depth):
        for num, (name, typ, tn) in msgs.get(m, {}).items():
            p = path + (num,)
            if typ == 'msg' and depth < 8:
                sub = resolve(msgs, tn, m)
                if sub:
                    subs.add(p)
                    if sub.endswith('EntityHeader'): ids.add(p + (1,))
                    walk(sub, p, depth + 1)
            elif name in ID_NAMES: ids.add(p)
    for f in fields:
        name, typ, tn = msgs['LandMessage'][f]
        if typ != 'msg': continue
        sub = resolve(msgs, tn, 'LandMessage')
        subs.add((f,))
        if sub.endswith('EntityHeader'): ids.add((f, 1))
        walk(sub, (f,), 1)
    return ids, subs

def field(msg, f):
    for ff, w, v in msg:
        if ff == f: return v
    return None

def set_field(msg, f, value):
    for e in msg:
        if e[0] == f: e[2] = value; return
    raise KeyError(f)

def bld(v):
    m = parse(v)
    d = {f: (struct.unpack('<f', x)[0] if w == 5 else x) for f, w, x in m}
    return field(parse(d[B_HEADER]), 1), d.get(B_TYPE), d.get(B_X, 0.0), d.get(B_Y, 0.0)

def main():
    src, schema, out = sys.argv[1], sys.argv[2], sys.argv[3]
    msgs = load_schema(schema)
    start = parse(open(src + '/step-002.pb', 'rb').read())
    done = parse(open(src + '/done.pb', 'rb').read())
    cur = parse(open(src + '/done-currency.pb', 'rb').read())
    awarded = field(cur, 3) or 0

    sb = {bld(v)[0]: v for f, w, v in start if f == F_BUILDING}
    db = {bld(v)[0]: v for f, w, v in done if f == F_BUILDING}
    removed = sorted(k for k in sb if k not in db)
    added = [db[k] for k in db if k not in sb]

    # the bonus: debris left on the open land
    inner = parse(field(done, F_INNER))
    blocks = field(inner, I_LANDBLOCKS)
    open_blocks = {i for i, c in enumerate(blocks) if c == ord('1')}
    bonus = []
    for k, v in db.items():
        hid, typ, x, y = bld(v)
        if typ not in DEBRIS: continue
        row, col = int((y - BLOCK_Y0) // BLOCK), int((x - BLOCK_X0) // BLOCK)
        if row * GRID + col in open_blocks: bonus.append(hid)
    n = len(bonus)
    donuts = int(round(n * CLEAN_DONUT_CHANCE))

    # sections the tutorial changed (all but the town's id and the buildings)
    def entries(msg, f): return [build([[ff, w, v]]) for ff, w, v in msg if ff == f]
    nums = sorted({f for f, w, v in start} | {f for f, w, v in done})
    replace = [f for f in nums if f not in (F_ID, F_BUILDING) and entries(start, f) != entries(done, f)]

    sections = []
    for f, w, v in done:
        if f not in replace: continue
        if f == F_USER:
            u = parse(v)
            set_field(u, U_EXPERIENCE, field(u, U_EXPERIENCE) + n * CLEAN_XP)
            set_field(u, U_MONEY, field(u, U_MONEY) + n * CLEAN_MONEY)
            v = build(u)
        if f == F_INNER:
            set_field(inner, I_NUMBUILDINGS, field(inner, I_NUMBUILDINGS) - n)
            v = build(inner)
        sections.append(build([[f, w, v]]))
    ids, subs = id_paths(msgs, replace + [F_BUILDING])
    town_s = field(parse(field(done, F_FRIEND)), FR_LASTPLAYED)   # the last moment of the recorded tutorial
    sinner = parse(field(start, F_INNER))

    def carr(name, data):
        h = ''.join('0x%02x,' % c + ('\n' if i % 24 == 23 else '') for i, c in enumerate(data))
        return 'static const unsigned char %s[] = {\n%s};\n' % (name, h)
    with open(out, 'w', newline='\n') as o:
        o.write('// made by tools/make_tutorial_recipe.py from a recorded tutorial; do not edit\n')
        o.write('static const uint32_t TUT_START_NEXTID = %d, TUT_START_BUILDINGS = %d;\n' %
                (field(sinner, I_NEXTID), field(sinner, I_NUMBUILDINGS)))
        o.write('static const uint32_t TUT_FIRST_BUILDING = %d;   // the lowest building id of the new town\n' % min(sb))
        o.write('static const int64_t TUT_TOWN_MS = %dLL;   // the town\'s date when the tutorial ended\n' % (town_s * 1000))
        o.write('static const int TUT_DONUTS = %d;            // donuts awarded by then (+ the bonus)\n' % (awarded + donuts))
        o.write('static const int TUT_BONUS_DEBRIS = %d, TUT_BONUS_MONEY = %d, TUT_BONUS_XP = %d, TUT_BONUS_DONUTS = %d;\n' %
                (n, n * CLEAN_MONEY, n * CLEAN_XP, donuts))
        o.write('static const uint32_t TUT_REMOVE[] = {%s};   // buildings (debris) gone\n' %
                ', '.join(str(k) for k in removed + sorted(bonus)))
        o.write('static const int TUT_REPLACE[] = {%s};   // LandMessage fields taken from the recipe\n' %
                ', '.join(str(f) for f in replace))
        o.write('static const uint32_t TUT_REMOVE_TYPE[] = {%s};   // their building types (checked)\n' %
                ', '.join(str(bld(sb[k] if k in sb else db[k])[2 - 1]) for k in removed + sorted(bonus)))
        pstr = lambda p: '"' + '.'.join(str(x) for x in p) + '"'
        o.write('static const char *TUT_ID_PATHS[] = {%s};   // object ids in the sections (moved per town)\n' %
                ', '.join(pstr(p) for p in sorted(ids)))
        o.write('static const char *TUT_MSG_PATHS[] = {%s};   // nested messages on the way to them\n' %
                ', '.join(pstr(p) for p in sorted(subs)))
        o.write(carr('TUT_SECTIONS', b''.join(sections)))
        o.write(carr('TUT_ADDED', b''.join(build([[F_BUILDING, 2, v]]) for v in added)))
    print('removed %d buildings (+%d bonus debris: %d cash, %d XP, %d donuts), added %d, %d sections replaced (%s), town date %d, donuts %d'
          % (len(removed), n, n * CLEAN_MONEY, n * CLEAN_XP, donuts, len(added), len(replace), replace, town_s, awarded + donuts))

main()
