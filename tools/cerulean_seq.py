"""cerulean_seq.py OUTDIR: Cerulean's battle sequences (L9-WILD-BATTLE-PLAN.md stage E4), composed from the game's own
records (tools/sesd.py) and written as OUTDIR/bin/battle/waza/sequence/<name>.bseq for runtime/services/fs.c to serve:
  cr_throw_0 .. cr_throw_3   a Poke Ball thrown at the wild Pokemon, 0..3 shakes, then it breaks free
  cr_catch                   the same with 3 shakes, then it clicks shut
  cr_faint                   a wild Pokemon faints: ee620 without the trainer's ball (beam, lights, sound)
Sources: ee420 (our send-out: the trainer's throw), ee410 (the opponent's send-out: the ball at battle position 4 and the
Pokemon shown / grown again), the Poke Ball's own capture motions (ob0204 pack: to_capture01_*) with the capture scene's
timing and sounds (capture_game.gfpak 0126-0131, 0143).
Usage: py -3 tools/cerulean_seq.py work/cerulean_romfs [ROMFS]   (ROMFS: the game's extracted romfs, default work/pikachu/romfs)
"""
import copy
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(__file__))
from sesd import Record, Sequence  # noqa: E402

OUT = sys.argv[1] if len(sys.argv) > 1 else 'work/cerulean_romfs'
ROMFS = sys.argv[2] if len(sys.argv) > 2 else 'work/pikachu/romfs'
SEQ = os.path.join(ROMFS, 'bin/battle/waza/sequence')
WILD = 4  # the opponent's battle position (ee410)


def load(name):
    return Sequence.read(open(os.path.join(SEQ, name + '.bseq'), 'rb').read())


ee420, ee410 = load('ee420'), load('ee410')


def find(seq, op, start=None, tindex=None, text=None, nth=0):
    hits = [r for r in seq.records if r.op == op and (start is None or r.start == start) and (tindex is None or r.tindex == tindex)
            and (text is None or any(t == text for _, t in r.strings()))]
    return copy.deepcopy(hits[nth])


def at(r, start, end=None, tindex=None):
    r = copy.deepcopy(r)
    r.start, r.end = start, start if end is None else end
    if tindex is not None: r.tindex = tindex
    return r


def named(r, name, start, end=None, tindex=None):
    r = at(r, start, end, tindex)
    off = r.strings()[0][0]
    field = 0x40 if r.op in (0x6a, 0x70, 0xaa) else 0x100
    r.payload[off:off + field] = name.encode().ljust(field, b'\0')[:field]
    return r


def words(r, values, start, end=None, side=None):
    """A copy with its payload's leading u32 / f32 values replaced (floats given as float)."""
    r = at(r, start, end)
    for i, v in enumerate(values):
        if v is None: continue
        struct.pack_into('<f' if isinstance(v, float) else '<I', r.payload, 4 * i, v)
    if side is not None: r.tside = side
    return r


# the game's records used as templates
ANIM = find(ee410, 0x6a, text='to_ee400_ball')           # play an animation on an object (slot 2: the ball)
SPAWN = find(ee410, 0x4e, tindex=2)                      # the ball object, slot 2
PLACE = find(ee410, 0x51, tindex=2)                      # ... at battle position 4
SOUND = find(ee420, 0x70, text='Play_SE_battle_sys_018_ball_throw')
SHOW = find(ee410, 0x0c, start=175)                      # 0x0c [pos, 1]: the Pokemon shown (ee410 175, side 0x6e)
SCALE0 = find(ee410, 0x07, start=175, nth=0)             # 0x07 [pos, 0.01 x3, 0, 0] at once
SCALE1 = find(ee410, 0x07, start=175, nth=1)             # 0x07 [pos, 1.0 x3, 0, 8] eased over its frames
SPAN = find(ee410, 0x00, start=112, tindex=2)            # a timed span on the ball's slot (keeps it alive)
CAMS = [r for r in ee410.records if r.op == 0x24]          # 0x24 [pos, ease, eye xyz, target xyz, fov, ...]: 2 x 2 sides
MOVE = find(ee410, 0x50)                                 # 0x50 [x, y, z, ...]: an object moved over its frames
BALLOUT = [r for r in ee410.records if 170 <= r.start <= 170 and r.op in (0x36, 0x3a, 0x44, 0x3e, 0x00) and r.tindex == 0]

# timing, in the battle sequences' frames: 60 a second (ee410 keeps the ball 66 frames for to_ee400_ball, a 68-frame
# motion at 60 fps). The ball's capture motions are 60 fps data too (ob0204 pack: fall 85 frames, yure 65 / 71 / 79,
# failure 71, success 116), and the capture scene's own sequences count in 30ths (0126..0131: 20, 43, 32 / 35 / 36, 37):
# with those numbers every motion was cut off halfway - the ball stopped mid-fall and didn't shake (RP6, 2026-11-16).
THROW_END = 16  # the ball appears this many frames after the throw's sound
ABSORB = 40      # absorb + close
FALL = 86
SHAKES = [65, 71, 79]
SHAKE_SOUNDS = ['Play_SE_hokaku_sys_005_ball_spin', 'Play_SE_hokaku_sys_028_ball_shake', 'Play_SE_hokaku_sys_029_ball_shake']
FAIL, SUCCESS = 74, 120
CAMLEN = 40      # the camera's move to its view
FLY = [float(v) for v in os.environ.get('CR_FLY', '300,40,0').split(',')]  # the ball's flight to its place above the Pokemon:
# a 0x50 move shifts an object by (x, y, z) over its frames; +x is away from the player's side (RP6, 2026-11-16)
SLOTS = [2, 3, 4, 5, 6, 12, 30]  # the balls' slots: 2..6 worked, 7 crashed (0x160 read); 12 and 30 are used by the game's own (ee433, ee410)
PARK = -2000.0
SOUND_ROW = 20
FAINT_SHRINK = (60, 88)  # the wild faint's shrink, frames (hidden at 89, as ee620)
FLYLEN = int(os.environ.get('CR_FLYLEN', '30'))
ARC = float(os.environ.get('CR_ARC', '50'))      # the flight's arc: how far above the straight line its top is
ARC_AXIS = int(os.environ.get('CR_ARC_AXIS', '1'))  # ... on this component of the 0x50 move
ARC_STEPS = int(os.environ.get('CR_ARC_STEPS', '30'))  # one piece a frame; 0: two eased moves over the straight one (tried: the ball dives into the ground)
ARC_EASE = [int(v) for v in os.environ.get('CR_ARC_EASE', '3,5').split(',')]  # the 0x50's easing, up and down (ew270's bob)
ARC_TOP = float(os.environ.get('CR_ARC_TOP', '0.55'))  # the share of the flight spent rising
SPIN = [float(v) for v in os.environ.get('CR_SPIN', '0,0,-720').split(',')]  # the ball's turns in flight (0x55, degrees; whole turns)
ROTATE = find(load('ew006'), 0x55)                         # 0x55 [x, y, z degrees, relative, easing]: an object turned over its frames
STAR = 'data:/bin/battle/waza/particle/ee003/ee003_star.ptcl'  # the stars of a rare Pokemon's entrance (ee003)
GONE = 70  # cr_catch: the caught ball goes this long before the sequence ends (its stars last 58 frames)
TAIL = int(os.environ.get('CR_TAIL', '420'))  # cr_catch: the caught ball stays this long after the click, under the battle's
# own "Gotcha!" (runtime/hle/wildbattle.c lets it through, CATCH_TAIL, and fades the screen out before the ball goes)
PTCL = [r for r in ee410.records if r.start == 170 and r.op in (0x36, 0x3a, 0x3e, 0x00) and r.tindex == 0]  # eb004_ballout, without its joint
PTCL_ROWS = [8, 9, 10]   # the ball's own lights: rows no ball (2..6, 12, 30), sound (20+) or the Pokemon's light (0) uses
PTCL_SCALE = [float(v) for v in os.environ.get('CR_PTCL_SCALE', '0.8,1.2').split(',')]
HOVER = float(os.environ.get('CR_HOVER', '59'))  # the ball's height while it takes the Pokemon in (PLACE's third offset; the second is sideways)


def put(height, frame, slot):
    r = words(PLACE, [None, None, None, float(height)], frame, frame)
    r.tindex = slot
    return r


def burst(frame, height, row, path=None, scale=None, length=58):
    """The ball-out light (eb004_ballout, ee410's) at the ball: placed as the ball is (PLACE's words) instead of on the
    Pokemon's waist, smaller, in a row of its own. path: another particle file in its place."""
    out = []
    scales = iter(scale or PTCL_SCALE)
    for r in PTCL:
        r = at(r, frame + (r.start - 170), frame + (length if r.end == 228 else r.end - 170), row)
        if r.op == 0x36 and path: r = named(r, path, r.start, r.end, row)
        if r.op == 0x3a:
            r.payload[:] = PLACE.payload
            struct.pack_into('<f', r.payload, 12, float(height))
        if r.op == 0x3e:
            v = next(scales)
            struct.pack_into('<3f', r.payload, 0, v, v, v)
        out.append(r)
    return out


def compose(shakes, caught):
    recs = []
    # 1. the throw: its sound only. The trainer's motions of ee420 can't be borrowed mid-battle - the trainer's model
    #    (ee420's 0x4e "0 4 1 0", object 1) is released after the send-out, and its lookup (f_7000a83d30 from the
    #    command handler f_7000aa1e30) returned null: a crash. (Seen on the RP6, 2026-11-16.)
    recs.append(at(SOUND, 0))
    # (the camera on the wild Pokemon, as when it is sent out: ee410's first view, as ONE record with no side code.
    # ee410 writes its camera once per side code, 0x6e / 0x6f; with that pair in our sequence the Pokemon never came
    # back after the burst, and with ee410's 0x31 too - RP6, 2026-11-16. CR_CAM=0 leaves the battle's own camera.)
    if os.environ.get('CR_CAM', '1') != '0':
        cam = at(CAMS[0], 2, 2 + CAMLEN)
        cam.tside = 0
        recs.append(cam)
    t = THROW_END
    # 2. the ball at the wild Pokemon (slot 2, position 4). One ball OBJECT PER MOTION, each made where the last one
    #    ended, as the game's own sequences give an object one motion: with one ball playing all of them, each further
    #    motion left 8 blocks in the battle's memory pool, and a battle that ends with blocks left waits for them for
    #    ever on a black screen, dumping the pool (RP6, 2026-11-16; CR_RESPAWN=0 for the single ball).
    #    (The capture motions: absorb and close play around the ball's own origin, and the fall starts HOVER above it
    #    and ends resting on the ground - so the ball is put that high until the fall. With the origin on the ground
    #    the ball lay half in it, then jumped up to fall.)
    motions = []  # (start frame, motion, height)
    ball0 = t
    # (the flight: put back by FLY at once, then moved by FLY over FLYLEN frames)
    back = words(MOVE, [-v for v in FLY], t, t)
    back.tindex = 2
    recs.append(back)
    # (an arc: the straight line in ARC_STEPS pieces, each with its share of a parabola ARC high on top; the pieces sum
    # to FLY exactly, so the ball ends where the absorb's ball is put)
    n = max(0, min(ARC_STEPS, FLYLEN))
    done, h0, f0 = [0.0, 0.0, 0.0], 0.0, t + 1
    if n == 0:
        # (three moves at once on the one ball, as the game's own eased moves - ew270: the straight flight without its
        # rise, and over it the rise slowing to the top, then the fall speeding up)
        flat = list(FLY)
        flat[ARC_AXIS] = 0.0
        top = t + round(FLYLEN * ARC_TOP)
        up, down = [0.0] * 3, [0.0] * 3
        up[ARC_AXIS], down[ARC_AXIS] = FLY[ARC_AXIS] + ARC, -ARC
        for piece in (words(MOVE, flat, t + 1, t + FLYLEN), words(MOVE, up + [1, ARC_EASE[0]], t + 1, top),
                      words(MOVE, down + [1, ARC_EASE[1]], top + 1, t + FLYLEN)):
            piece.tindex = 2
            recs.append(piece)
    if any(SPIN):
        turn = words(ROTATE, SPIN + [1, 0], t + 1, t + FLYLEN)
        turn.tindex, turn.tside = 2, 0
        recs.append(turn)
    for k in range(1, n + 1):
        f1 = t + round(FLYLEN * k / n)
        s = (f1 - t) / FLYLEN  # (each piece's share is its frames': an even speed whatever the step count)
        h = 4 * ARC * s * (1 - s)
        step = [FLY[i] * s - done[i] for i in range(3)] if k < n else [FLY[i] - done[i] for i in range(3)]
        done = [done[i] + step[i] for i in range(3)]
        step[ARC_AXIS] += h - h0
        h0 = h
        piece = words(MOVE, step, f0, f1)
        piece.tindex = 2
        recs.append(piece)
        f0 = f1 + 1
    t += FLYLEN + 2
    # 3. absorbed: the ball's absorb motion, the Pokemon shrunk to nothing and hidden
    motions.append((t, 'to_capture01_absorb', HOVER))
    if os.environ.get('CR_PTCL', '1') != '0': recs += burst(t + 2, HOVER, PTCL_ROWS[0])  # (the ball opens)
    recs.append(named(SOUND, 'Play_SE_hokaku_sys_003_absorption', t))
    recs.append(words(SCALE1, [WILD, 0.01, 0.01, 0.01, 0, 4], t, t + 24))
    recs.append(words(SHOW, [WILD, 0], t + 26))
    motions.append((t + 28, 'to_capture01_close', HOVER))
    t += ABSORB
    # 4. the fall to the ground
    motions.append((t, 'to_capture01_fall', 0.0))
    recs.append(named(SOUND, 'Play_SE_battle_sys_001_ball_drop', t + 40))
    t += FALL
    # 5. the shakes
    for k in range(shakes):
        motions.append((t, f'to_capture01_yure0{k + 1}', 0.0))
        recs.append(named(SOUND, SHAKE_SOUNDS[k], t + 8))
        t += SHAKES[k]
    # 6. the end
    if caught:
        motions.append((t, 'to_capture01_success', 0.0))
        recs.append(named(SOUND, 'Play_SE_hokaku_sys_008_ball_close', t + 4))
        if os.environ.get('CR_PTCL', '1') != '0': recs += burst(t + 4, 10.0, PTCL_ROWS[2], STAR, [0.8, 0.8], 68)  # (the click's stars)
        t += SUCCESS + TAIL
        # (the ball goes in a burst of stars GONE frames before the end - the nickname's question is up by then,
        # runtime/hle/wildbattle.c nickname_prompt - instead of vanishing with the sequence)
        gone = t - GONE
        if os.environ.get('CR_PTCL', '1') != '0': recs += burst(gone, 10.0, PTCL_ROWS[1], STAR, [0.8, 0.8], 58)
    else:
        motions.append((t, 'to_capture01_failure', 0.0))
        recs.append(named(SOUND, 'Play_SE_hokaku_sys_006_ball_open', t + 4))
        if os.environ.get('CR_PTCL', '1') != '0': recs += burst(t + 6, 0.0, PTCL_ROWS[1])  # (the ball bursts open)
        for r in BALLOUT:  # the ball-out light on the Pokemon, as when it is sent out
            recs.append(at(r, t + 8, t + 8 + (r.end - r.start)))
        recs.append(words(SHOW, [WILD, 1], t + 12))
        recs.append(words(SCALE0, [WILD], t + 12))
        recs.append(words(SCALE1, [WILD], t + 12, t + 42))
        t += FAIL
    # (the ball objects and their motions; the first one is made at the flight's start)
    respawn = os.environ.get('CR_RESPAWN', '1') != '0'
    # (each ball takes a slot of its own, 2 and up: a slot used again - at once, or 12 frames after its ball ended -
    # gave the new ball's motion an object without its animation part, a null in f_7000a9fd80: a crash. RP6, 2026-11-16.)
    # (and every ball is made at the sequence's first frame, parked PARK below the ground, put in its place when its
    # motion starts and parked again when the next one's does: a ball made in the frame of its motion crashed at a
    # different motion each run - the motion found the new object's parts not loaded yet.)
    for k, (start, name, height) in enumerate(motions):
        end = motions[k + 1][0] if k + 1 < len(motions) else t
        slot = SLOTS[k] if respawn else 2
        show = ball0 if k == 0 else start
        if respawn:
            recs += [at(SPAWN, 0, t, slot), put(PARK, 0, slot), at(SPAN, 0, t, slot), put(height, show, slot)]
            if k + 1 < len(motions): recs.append(put(PARK, end, slot))
            elif caught: recs.append(put(PARK, gone + 4, slot))
        elif k == 0:
            recs += [at(SPAWN, show, t, slot), put(height, show, slot), at(SPAN, show, t, slot)]
        elif height != motions[k - 1][2]:
            recs.append(put(height, start, slot))
        recs.append(named(ANIM, name, start, tindex=slot))
    # (the game writes each Pokemon record for both of its sides, 0x6e and 0x6f, as ee410 does)
    for r in list(recs):
        if r.op in (0x0c, 0x07) and r.tside == 0x6e:
            twin = copy.deepcopy(r)
            twin.tside = 0x6f
            recs.append(twin)
    # (Slots: a record's target index is its row in the sequence, and a row holds ONE object - a model, a particle, a
    # sound - that the row's other records act on. Each sound gets a row of its own, 20 and up, as the game's do
    # (ee420's 0, 1, 2; ee410's 11, 12, 13). RP6, 2026-11-16: with all six sounds in row 0, each new one orphaned the
    # last one's 8 blocks in the battle's memory pool, and a battle that ends with blocks left there waits for them
    # for ever on a black screen, dumping the pool to the log - after a win, a run or a loss alike. With the sounds in
    # rows the balls use (2..6, 12) the ball-out light went astray and the Pokemon was not shown again.)
    sounds = [x for x in recs if x.op == 0x70]
    for k, r in enumerate(sounds):
        r.tindex = SOUND_ROW + k
    # (research: CR_DROP=70,6a,... leaves out every record of those opcodes; CR_DROPSE=hokaku the sounds with that in their name)
    drop = {int(x, 16) for x in os.environ.get('CR_DROP', '').split(',') if x}
    dropse = os.environ.get('CR_DROPSE')
    recs = [r for r in recs if r.op not in drop and not (dropse and r.op == 0x70 and any(dropse in x for _, x in r.strings()))]
    # (the game's files are in start order; within a frame an object is made, then placed, then the rest)
    recs.sort(key=lambda r: (r.start, {0x4e: 0, 0x51: 1}.get(r.op, 2)))
    s = copy.deepcopy(ee420)
    s.records = recs
    s.frames = max([t + 4] + [r.end for r in recs])
    return s


def compose_faint():
    """cr_faint: a wild Pokemon faints and shrinks away. The game's faint, ee620, is a trainer's: after the faint motion
    the Pokemon is taken back into its ball - the beam (ee600_line), the light at its centre (ee600_center), the absorb
    particles (ee600_absorb) and the ball's sound. Without those: the camera, the cry, the faint motion, then the
    shrink (ee620's own 0x07 to 0.01, 8 frames from 80; here slower, from FAINT_SHRINK) and the Pokemon hidden."""
    s = load('ee620')
    beam = {0x36, 0x3d, 0x40, 0x3e, 0x3a, 0x43}
    recs = []
    for r in s.records:
        if r.op in beam: continue
        if r.op == 0x70 and any('poke_ball' in x for _, x in r.strings()): continue
        if r.op == 0x00 and r.start in (79, 96): continue  # (the particles' rows)
        if r.op == 0x07 and r.start == 80: r.start, r.end = FAINT_SHRINK
        if r.start >= 149: r.start -= 40; r.end -= 40  # (the end's records: nothing is left to wait for)
        recs.append(r)
    s.records = recs
    s.frames = 110
    return s


os.makedirs(os.path.join(OUT, 'bin/battle/waza/sequence'), exist_ok=True)
out = {f'cr_throw_{k}': compose(k, False) for k in range(4)}
out['cr_catch'] = compose(3, True)
out['cr_faint'] = compose_faint()
for name, s in out.items():
    b = s.write()
    assert Sequence.read(b).write() == b
    p = os.path.join(OUT, 'bin/battle/waza/sequence', name + '.bseq')
    open(p, 'wb').write(b)
    print(f'{p}: {s.frames} frames, {len(s.records)} records, {len(b)} bytes')
