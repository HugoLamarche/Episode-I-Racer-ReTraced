"""A recording made in the game (Alt+L with the EP1ReTraced ddraw.dll; ep1-retraced\\captures\\*.swcap): its
frames and tags, and the bridge (what EP1ReTraced follows) at any frame.

    capinfo.py <file.swcap>                       what is in it: size, length, tags
    capinfo.py <file.swcap> --at <position>       the game's state there
    capinfo.py <file.swcap> --at <position> --instances    with every mesh group listed
    capinfo.py <file.swcap> --draws <position> [--world] [--box x0 y0 x1 y1] [--texture <out.png> <hash>]
        the game's draws in the frame drawn at or after it (--world: of one drawn with its whole
        world): states, texture (size, how much of it is see-through), where on screen; --box only
        those over that rectangle (back buffer pixels); --texture saves one texture as a PNG

<position>: a frame number, or a tag ("mark2", "race-start#2", "race:#1": the first tag beginning
"race:"), then "+N" / "-N" frames. The layout follows EP1ReTraced's src/swe1r_capture.h and
src/swe1r_bridge.h (the sizes are checked against the file's)."""
import ctypes as C
import struct
import sys
from collections import Counter

# ---------------------------------------------------------------- swe1r_bridge.h (version 19; 18 without the track's groups, 17 without the dynamic meshes too)
BRIDGE_VERSION = 19
MAX_PODS, POD_PARTS, LOADED_MODELS, MAX_INSTANCES = 20, 75, 64, 4096
MASK_WORDS, MAX_KEPT, MAX_MATERIALS, VIEWPORTS = 16, 256, 1024, 4
MAX_DYNAMIC, DYNAMIC_VERTICES, MAX_TRACK_GROUPS = 64, 4096, 2048
NODE_BY_MESH = 0x80000000


class Pod(C.Structure):
    _fields_ = [('podModel', C.c_int32), ('flags', C.c_uint32), ('smokeUv', (C.c_int16 * 2) * 2),
                ('smokeColor', (C.c_uint8 * 4) * 2), ('transform', C.c_float * 16), ('parts', (C.c_float * 16) * POD_PARTS)]


class Viewport(C.Structure):
    _fields_ = [('flags', C.c_uint32), ('rect', C.c_int32 * 4), ('camera', C.c_float * 16), ('fovDegrees', C.c_float),
                ('aspectRatio', C.c_float), ('rootModel', C.c_int32), ('nodeFlags', C.c_uint32 * 2)]


class Instance(C.Structure):
    _fields_ = [('model', C.c_int32), ('node', C.c_uint32), ('transform', C.c_float * 12)]


class Group(C.Structure):
    _fields_ = [('model', C.c_int32), ('node', C.c_uint32)]


class Material(C.Structure):
    _fields_ = [('model', C.c_int32), ('material', C.c_uint32), ('uv', C.c_int16 * 2), ('color', C.c_uint8 * 4), ('texture', C.c_uint32)]


class Dynamic(C.Structure):
    _fields_ = [('model', C.c_int32), ('mesh', C.c_uint32), ('first', C.c_uint32), ('count', C.c_uint32)]


class TrackGroup(C.Structure):
    _fields_ = [('node', C.c_uint32), ('transform', C.c_float * 12)]


class Bridge(C.Structure):
    _fields_ = [('magic', C.c_uint32), ('version', C.c_uint32), ('sequence', C.c_uint32), ('frame', C.c_uint32),
                ('racing', C.c_uint32), ('planet', C.c_int32), ('planetTrackNumber', C.c_int32), ('camera', C.c_float * 16),
                ('fovDegrees', C.c_float), ('aspectRatio', C.c_float), ('viewport', C.c_int32 * 4), ('nearClip', C.c_float),
                ('farClip', C.c_float), ('replaceWorld', C.c_uint32), ('playFromTracer', C.c_uint32), ('gameInputHeld', C.c_uint32),
                ('wantFrames', C.c_uint32), ('tracerArea', C.c_int32 * 4), ('tracerWindow', C.c_uint32),
                ('meshGroupsDrawn', C.c_uint32), ('meshGroupsSkipped', C.c_uint32), ('loadedModelCount', C.c_uint32),
                ('loadedModels', C.c_int32 * LOADED_MODELS), ('podCount', C.c_uint32), ('pods', Pod * MAX_PODS),
                ('instanceCount', C.c_uint32), ('instances', Instance * MAX_INSTANCES), ('drawnModels', C.c_uint32 * MASK_WORDS),
                ('keptCount', C.c_uint32), ('kept', Group * MAX_KEPT), ('viewports', Viewport * VIEWPORTS),
                ('sunCoverBeat', C.c_uint32), ('sunCover', C.c_int32 * 2), ('materialCount', C.c_uint32),
                ('materials', Material * MAX_MATERIALS), ('podTurnRates', C.c_float * MAX_PODS),
                ('removedNodeCount', C.c_uint32), ('removedNodes', C.c_uint32 * 200),
                ('unused', C.c_uint32 * (16642 - MAX_PODS - 1 - 200)),
                ('trackGroupCount', C.c_uint32), ('trackGroups', TrackGroup * MAX_TRACK_GROUPS)]


# ---------------------------------------------------------------- swe1r_capture.h
MAGIC, VERSION, KEY_INTERVAL = 0x50435753, 2, 120
FRAME, TAG, GFX, BLOB = 0x4D415246, 0x20474154, 0x20584647, 0x424F4C42
GFXHDR = struct.Struct('<IIdIIII')  # frame flags time width height rawSize packedSize
BLOBHDR = struct.Struct('<QIIIIII')  # hash kind width height rawSize packedSize pad
KEYFRAME, PHOTO, MENU = 1, 2, 4
HEADER = struct.Struct('<6IQI7I')          # magic version bridgeVersion bridgeSize width height started modelBlockSize pad
FRAMEHDR = struct.Struct('<IId2I2iIi2iII4I')  # index flags time width height input(cursor2 buttons wheel mouse2 keyCount pad) keyEvents bridgeSize packedSize pad
CAMREC = struct.Struct('<dI7f')  # time frame eye3 forward3 fov (Swe1rCaptureCamera)
CAMR = 0x524d4143
TAGREC = struct.Struct('<II40s')

# The Windows Compression API (XPRESS_HUFF), as the DLL packs the bridge.
_cabinet = C.WinDLL('cabinet') if sys.platform == 'win32' else None
XPRESS_HUFF = 4


def _handle(create):
    h = C.c_void_p()
    if not create(XPRESS_HUFF, None, C.byref(h)):
        raise OSError('no (de)compressor')
    return h


def decompress(data, size):
    h = _handle(_cabinet.CreateDecompressor)
    out = C.create_string_buffer(size)
    got = C.c_size_t()
    ok = _cabinet.Decompress(h, data, C.c_size_t(len(data)), out, C.c_size_t(size), C.byref(got))
    _cabinet.CloseDecompressor(h)
    if not ok or got.value != size:
        raise ValueError('bad bridge data')
    return out.raw


def compress(data):
    h = _handle(_cabinet.CreateCompressor)
    out = C.create_string_buffer(len(data) + 4096)
    got = C.c_size_t()
    ok = _cabinet.Compress(h, data, C.c_size_t(len(data)), out, C.c_size_t(len(out)), C.byref(got))
    _cabinet.CloseCompressor(h)
    if not ok:
        raise ValueError('cannot compress')
    return out.raw[:got.value]


class Capture:
    def __init__(self, path):
        self.data = open(path, 'rb').read()
        h = HEADER.unpack_from(self.data, 0)
        if h[0] != MAGIC or not 1 <= h[1] <= VERSION:
            raise ValueError(f'{path} is not a recording (or an older kind)')
        self.bridgeVersion, self.bridgeSize, self.width, self.height, self.started, self.modelBlockSize = h[2:8]
        older = ((self.bridgeVersion == 17 and self.bridgeSize == Bridge.podTurnRates.offset) or
                 (self.bridgeVersion == 18 and self.bridgeSize == Bridge.trackGroupCount.offset))
        if not older and (self.bridgeSize != C.sizeof(Bridge) or self.bridgeVersion != BRIDGE_VERSION):
            raise ValueError(f'bridge version {self.bridgeVersion} ({self.bridgeSize} bytes); this script knows '
                             f'{BRIDGE_VERSION} ({C.sizeof(Bridge)} bytes)')
        self.version = h[1]
        self.frames, self.tags = [], []  # frames: (header tuple, keys offset, packed offset)
        self.cameras = []  # photo mode's camera: (time, frame, eye3, forward3, fov)
        self.gfx, self.blobs = [], {}  # gfx: header tuples; blobs: hash -> header tuple
        at = HEADER.size
        while at + 8 <= len(self.data):
            kind, size = struct.unpack_from('<II', self.data, at)
            payload = at + 8
            if payload + size > len(self.data):
                break  # cut short (the game ended while recording)
            if kind == FRAME:
                f = FRAMEHDR.unpack_from(self.data, payload)
                keys = payload + FRAMEHDR.size
                self.frames.append((f, keys, keys + f[13] * 4))
            elif kind == GFX:
                self.gfx.append(GFXHDR.unpack_from(self.data, payload))
            elif kind == BLOB:
                b = BLOBHDR.unpack_from(self.data, payload)
                self.blobs[b[0]] = b
            elif kind == CAMR:
                self.cameras.append(CAMREC.unpack_from(self.data, payload))
            elif kind == TAG:
                frame, manual, name = TAGREC.unpack_from(self.data, payload)
                self.tags.append([frame, bool(manual), name.split(b'\0')[0].decode()])
            at = payload + size
        # Tags as list positions (dropped frames leave the index gaps).
        indices = [f[0][0] for f in self.frames]
        import bisect
        for t in self.tags:
            t[0] = min(bisect.bisect_left(indices, t[0]), len(self.frames) - 1)

    def time(self, i):
        return self.frames[i][0][2]

    def flags(self, i):
        return self.frames[i][0][1]

    def find(self, position):
        name, offset = position, 0
        for sign in '+-':
            head, sep, tail = name.rpartition(sign)
            if sep and head and tail.isdigit():
                name, offset = head, int(tail) * (1 if sign == '+' else -1)
                break
        name = name.removeprefix('frame:')
        if name.isdigit():
            frame = int(name)
        else:
            nth = 1
            if '#' in name:
                name, n = name.split('#', 1)
                nth = max(1, int(n))
            hits = [t[0] for t in self.tags if (t[2].startswith(name) if name.endswith(':') else t[2] == name)]
            if len(hits) < nth:
                return None
            frame = hits[nth - 1]
        return max(0, min(frame + offset, len(self.frames) - 1))

    def bridge(self, index):
        start = index
        while start > 0 and not self.flags(start) & KEYFRAME:
            start -= 1
        state = None
        for i in range(start, index + 1):
            f, _, packed = self.frames[i]
            raw = self.data[packed:packed + f[15]]
            delta = raw if f[15] == self.bridgeSize else decompress(raw, self.bridgeSize)
            if f[1] & KEYFRAME or state is None:
                state = bytearray(delta)
            else:
                state = _xor(state, delta)
        return Bridge.from_buffer_copy(bytes(state) + bytes(C.sizeof(Bridge) - len(state)))

    def keys(self, index):
        f, keys, _ = self.frames[index]
        return struct.unpack_from(f'<{f[13]}I', self.data, keys)


def _xor(a, b):
    n = len(a)
    return bytearray((int.from_bytes(a, 'little') ^ int.from_bytes(b, 'little')).to_bytes(n, 'little'))


def flagnames(flags):
    return ' '.join(n for bit, n in ((KEYFRAME, 'key'), (PHOTO, 'photo'), (MENU, 'menu')) if flags & bit)


def summary(cap, path):
    n = len(cap.frames)
    length = cap.time(n - 1) if n else 0.0
    dropped = (cap.frames[-1][0][0] + 1 - n) if n else 0
    print(f'{path}: {len(cap.data) // 1024} KB, {n} frames ({dropped} dropped), {length:.1f} s, game {cap.width}x{cap.height}, '
          f'model block {cap.modelBlockSize} bytes')
    if cap.version >= 2:
        world = [g for g in cap.gfx if g[1] & 1]
        print(f"  drawing: {len(cap.gfx)} frames ({len(world)} with the game's own world), "
              f'{sum(g[6] for g in cap.gfx) // 1024} KB packed ({sum(g[5] for g in cap.gfx) // 1024} KB raw); '
              f'{len(cap.blobs)} pictures, {sum(b[5] for b in cap.blobs.values()) // 1024} KB packed')
    for frame, manual, name in cap.tags:
        print(f'  {name:16s} frame {frame:6d}  {cap.time(frame):8.2f} s{"  (F9)" if manual else ""}')


def show(cap, index, instances):
    f = cap.frames[index][0]
    b = cap.bridge(index)
    print(f'frame {index} (recorded #{f[0]}), {f[2]:.3f} s, {f[3]}x{f[4]}, {flagnames(f[1]) or "-"}, game frame {b.frame}')
    print(f'  input: cursor {f[5]},{f[6]} buttons {f[7]} wheel {f[8]} mouse {f[9]},{f[10]} keys {f[11]} (+{f[13]} now: '
          f'{" ".join(hex(k) for k in cap.keys(index))})')
    c = b.camera
    print(f'  racing {b.racing}, planet {b.planet} track {b.planetTrackNumber}, camera at {c[12]:.1f} {c[13]:.1f} {c[14]:.1f} '
          f'forward {c[4]:.2f} {c[5]:.2f} {c[6]:.2f}, fov {b.fovDegrees:.1f}')
    for i, v in enumerate(b.viewports):
        print(f'  viewport {i}: flags {v.flags:x}, rect {list(v.rect)}, root model {v.rootModel}, node flags {v.nodeFlags[0]:x} '
              f'{v.nodeFlags[1]:x}, fov {v.fovDegrees:.1f}')
    print(f'  loaded models: {list(b.loadedModels[:min(b.loadedModelCount, LOADED_MODELS)])}')
    for i in range(min(b.podCount, MAX_PODS)):
        p = b.pods[i]
        print(f'  pod {i}: model {p.podModel}, flags {p.flags:x} (lod {p.flags >> 8}), at {p.transform[12]:.1f} {p.transform[13]:.1f} '
              f'{p.transform[14]:.1f}')
    count = min(b.instanceCount, MAX_INSTANCES)
    models = Counter(b.instances[i].model for i in range(count))
    print(f'  {count} mesh groups ({b.meshGroupsDrawn} drawn by the game, {b.meshGroupsSkipped} left out): '
          + ', '.join(f'model {m} x{k}' for m, k in sorted(models.items())))
    if instances:
        for i in range(count):
            it = b.instances[i]
            t = it.transform
            print(f'    {"copy of" if it.node & NODE_BY_MESH else "in"} model {it.model} +0x{it.node & ~NODE_BY_MESH:x}: '
                  f'at {t[9]:.1f} {t[10]:.1f} {t[11]:.1f}')
    print(f'  {min(b.materialCount, MAX_MATERIALS)} materials, sun cover {list(b.sunCover)}, kept groups {b.keptCount}')
    print(f'  turn rates {[round(b.podTurnRates[i], 2) for i in range(min(b.podCount, MAX_PODS))]}')
    print(f'  track pieces taken away {[hex(b.removedNodes[i]) for i in range(min(b.removedNodeCount, 200))]}')


# The renderer's commands (swe1r_capture.h).
OP_SNAPSHOT, OP_STATE, OP_STAGE, OP_TEXTURE, OP_VIEWPORT, OP_DRAW, OP_CLEAR, OP_FILL, OP_WRITE, OP_BLIT, OP_FOR = range(1, 12)
RS = {14: 'zwrite', 15: 'alphatest', 19: 'src', 20: 'dst', 21: 'texblend', 24: 'aref', 25: 'afunc', 27: 'blend', 41: 'colorkey'}


def gfx_frames(cap):
    """The GFX chunks: (header, payload offset)."""
    out, at = [], HEADER.size
    while at + 8 <= len(cap.data):
        kind, size = struct.unpack_from('<II', cap.data, at)
        if at + 8 + size > len(cap.data):
            break
        if kind == GFX:
            out.append((GFXHDR.unpack_from(cap.data, at + 8), at + 8 + GFXHDR.size))
        at += 8 + size
    return out


def blob_data(cap, h):
    b = cap.blobs[h]
    at = None
    # (blobs: found again by walking; few are asked for)
    pos = HEADER.size
    while pos + 8 <= len(cap.data):
        kind, size = struct.unpack_from('<II', cap.data, pos)
        if kind == BLOB and struct.unpack_from('<Q', cap.data, pos + 8)[0] == h:
            at = pos + 8 + BLOBHDR.size
            break
        pos += 8 + size
    raw = cap.data[at:at + b[5]]
    return b, raw if b[5] == b[4] else decompress(raw, b[4])


def texture_stats(cap, h, cache={}):
    if h in cache:
        return cache[h]
    if h not in cap.blobs:
        cache[h] = None
        return None
    b, data = blob_data(cap, h)
    alpha = data[3::4]
    n = max(1, len(alpha))
    cache[h] = (b[2], b[3], sum(1 for a in alpha if a < 128) / n, sum(1 for a in alpha if 0 < a < 255) / n)
    return cache[h]


def draws(cap, position, world, box):
    target = cap.find(position)
    if target is None:
        print(f'no {position}')
        return
    recorded = cap.frames[target][0][0]
    frames = [g for g in gfx_frames(cap) if g[0][0] >= recorded and (not world or g[0][1] & 3)]
    if not frames:
        print('no drawing there')
        return
    header, at = frames[0]
    raw = cap.data[at:at + header[6]]
    cmds = raw if header[6] == header[5] else decompress(raw, header[5])
    print(f'frame {header[0]} ({"both pictures" if header[1] & 2 else "its own world" if header[1] & 1 else "with EP1ReTraced"}), {header[3]}x{header[4]}, {len(cmds)} bytes of commands')
    rs = [0] * 256
    tex, texflags = 0, 0
    p, n = 0, 0
    u32 = lambda o: struct.unpack_from('<I', cmds, o)[0]
    while p + 4 <= len(cmds):
        op = u32(p)
        p += 4
        if op == OP_SNAPSHOT:
            rs = list(struct.unpack_from('<256I', cmds, p))
            p += 4 * 288
        elif op == OP_STATE:
            rs[u32(p)] = u32(p + 4)
            p += 8
        elif op == OP_STAGE:
            p += 12
        elif op == OP_VIEWPORT:
            p += 44
        elif op == OP_TEXTURE:
            tex = u32(p) | u32(p + 4) << 32
            texflags = u32(p + 8)
            p += 12
        elif op == OP_DRAW:
            ptype, fvf, vc, ic = struct.unpack_from('<4I', cmds, p)
            p += 16
            texcount = (fvf >> 8) & 15
            stride = 12 + (4 if fvf & 0xE == 4 else 0) + (4 if fvf & 0x40 else 0) + (4 if fvf & 0x80 else 0) + 8 * texcount
            xs = [struct.unpack_from('<f', cmds, p + i * stride)[0] for i in range(vc)]
            ys = [struct.unpack_from('<f', cmds, p + i * stride + 4)[0] for i in range(vc)]
            p += (stride * vc + 2 * ic + 3) & ~3
            n += 1
            x0, y0, x1, y1 = min(xs), min(ys), max(xs), max(ys)
            if box and (x1 < box[0] or x0 > box[2] or y1 < box[1] or y0 > box[3]):
                continue
            st = texture_stats(cap, tex) if tex else None
            states = ' '.join(f'{v}={rs[k]}' for k, v in RS.items() if rs[k])
            t = f'tex {tex:016x} {st[0]}x{st[1]} see-through {st[2]:.0%} partial {st[3]:.0%} flags {texflags}' if st else 'untextured'
            print(f'  draw {n}: {vc} vertices, {ic // 3 if ic else vc // 3} triangles, at {x0:.0f},{y0:.0f}-{x1:.0f},{y1:.0f}; {t}; {states}')
        elif op == OP_CLEAR:
            count = u32(p)
            p += 16 + 16 * count
        elif op == OP_FILL:
            p += 32
        elif op == OP_WRITE:
            p += 28
        elif op == OP_BLIT:
            p += 40
        elif op == OP_FOR:
            print(f'  for {("both", "the game\'s own picture", "the picture with EP1ReTraced")[u32(p)]}:')
            p += 4
        else:
            print(f'  unknown command {op}')
            break


def save_texture(cap, h, out):
    """A texture blob as a PNG (no PIL: written by hand)."""
    import zlib
    b, data = blob_data(cap, h)
    w, ht = b[2], b[3]
    rows = b''.join(b'\0' + data[y * w * 4:(y + 1) * w * 4] for y in range(ht))
    chunk = lambda t, d: struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)
    png = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, ht, 8, 6, 0, 0, 0)) + chunk(b'IDAT', zlib.compress(rows)) + chunk(b'IEND', b'')
    open(out, 'wb').write(png)
    print(f'saved {out} ({w}x{ht})')


def main():
    args = sys.argv[1:]
    if not args:
        print(__doc__)
        return 1
    path = args[0]
    cap = Capture(path)
    if '--texture' in args:
        i = args.index('--texture')
        save_texture(cap, int(args[i + 2], 16), args[i + 1])
    elif '--draws' in args:
        box = None
        if '--box' in args:
            i = args.index('--box')
            box = [float(v) for v in args[i + 1:i + 5]]
        draws(cap, args[args.index('--draws') + 1], '--world' in args, box)
    elif '--at' in args:
        position = args[args.index('--at') + 1]
        index = cap.find(position)
        if index is None:
            print(f'no {position}')
            return 1
        show(cap, index, '--instances' in args)
    else:
        summary(cap, path)
    return 0


if __name__ == '__main__':
    sys.exit(main())
