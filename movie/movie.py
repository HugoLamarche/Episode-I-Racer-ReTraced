"""A video of the mod made from a shot list, by EP1ReTraced in one run: camera flights over the tracks, races captured
in the game, titles, wipes between the original picture and the path traced one, fades.

    python movie/movie.py list  movie/example.toml            its shots and their times
    python movie/movie.py build movie/example.toml            the video: movie/out/example.mp4

    --only a,b      those shots alone            --hdr        in HDR10 (H.265)
    --final         better quality (H.265)       --size 3840x2160
    --game DIR      the game's folder (found through Steam otherwise)

Needs Python 3.11 or later, nothing else. It uses the EP1ReTraced built here (build\\release), else the one installed
in the game. movie/README.md tells how to write a shot list.

How it works: this script starts EP1ReTraced with its control channel on (tools/ep1retraced_control.py), writes it a script
of every frame (src/movie.h) and asks for the video. A captured race is played by the mod's own ddraw.dll
(ddraw/src/replay.cpp), started from here too, which sends its pictures to EP1ReTraced through a pipe of this computer.
EP1ReTraced itself starts no program. Settings, logs and scripts go to movie/work, videos to movie/out.
"""
import argparse
import bisect
import ctypes
import math
import os
import re
import shutil
import subprocess
import sys
import threading
import time
import tomllib
import winreg

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
WORK, OUT = os.path.join(HERE, 'work'), os.path.join(HERE, 'out')
sys.path.insert(0, os.path.join(REPO, 'tools'))
import capinfo  # noqa: E402
import ep1retraced_control as control  # noqa: E402

GAME = os.path.join('steamapps', 'common', 'Star Wars Episode I Racer')
SIDES = ('before', 'after')
PAPER_WHITE, PEAK = 203, 1000  # (nits, in HDR)

# How the path traced picture is rendered: a settings file for these runs alone (never the player's), changed by the
# shot list's [settings].
SETTINGS = {
    'dlss': 'DLAA', 'rayReconstruction': 1, 'denoiser': 1, 'frameGeneration': 0, 'tracerShows': 0, 'bounces': 3, 'relief': 2,
    'textureFilter': 16, 'parallaxSteps': 16, 'motionBlur': 1, 'motionBlurTrackShutter': 0.25, 'motionBlurPodShutter': 0.5,
    'detailedRacers': 1, 'menuAtStart': 0, 'headlightText': 0, 'paperWhite': PAPER_WHITE, 'peak': PEAK, 'vsync': 0,
}


def die(text):
    sys.exit('movie: ' + text)


def smooth(x):
    x = min(max(x, 0.0), 1.0)
    return x * x * x * (x * (6 * x - 15) + 10)


# ---------------------------------------------------------------- where things are
def find_game():
    """The game's folder: in any of Steam's libraries."""
    try:
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, r'Software\Valve\Steam') as k:
            steam = winreg.QueryValueEx(k, 'SteamPath')[0]
    except OSError:
        return ''
    libraries = [steam]
    try:
        with open(os.path.join(steam, 'steamapps', 'libraryfolders.vdf'), encoding='utf-8') as f:
            libraries += [m.replace('\\\\', '\\') for m in re.findall(r'"path"\s+"([^"]+)"', f.read())]
    except OSError:
        pass
    return next((os.path.normpath(os.path.join(x, GAME)) for x in libraries if os.path.isdir(os.path.join(x, GAME))), '')


class Places:
    def __init__(self, game):
        self.game = game or find_game()
        installed = os.path.join(self.game, 'ep1-retraced')
        built = os.path.join(REPO, 'build', 'release', 'EP1ReTraced.exe')
        self.exe = built if os.path.exists(built) else os.path.join(installed, 'app', 'EP1ReTraced.exe')
        if not os.path.exists(self.exe):
            die('no EP1ReTraced: build it, or install it in the game (--game DIR: the game\'s folder)')
        dll = os.path.join(REPO, 'ddraw', 'build', 'ddraw.dll')
        self.dll = dll if os.path.exists(dll) else os.path.join(self.game, 'ddraw.dll')
        self.captures = os.path.join(installed, 'captures')
        self.flights = os.path.join(os.path.dirname(self.exe), 'flights')


# ---------------------------------------------------------------- the shot list
class Title:
    """A line of text (and a smaller one): "text", or { text, small, at, for, fade, place, size }."""

    def __init__(self, t, shot):
        t = {'text': t} if isinstance(t, str) else t
        self.text, self.small = t.get('text', ''), t.get('small', '')
        self.at, self.fade = float(t.get('at', 0.3)), float(t.get('fade', 0.35))
        self.time = float(t.get('for', max(0.5, shot.length - self.at - 0.3) if shot else 3.0))
        self.place = t.get('place', 'centre' if shot and shot.kind == 'card' else 'upper')
        self.size = float(t.get('size', 1.0))
        if self.place not in ('upper', 'top', 'centre', 'bottom'):
            die(f'title "{self.text}": place is upper, top, centre or bottom')


class Shot:
    def __init__(self, d, n):
        self.d, self.name = d, d.get('name', f'shot{n + 1}')
        self.kind = next((k for k in ('capture', 'flight', 'track') if k in d), 'card')
        self.length, self.speed = float(d.get('length', 3.0)), float(d.get('speed', 1.0))
        self.show = d.get('show', 'compare' if 'wipe' in d else 'after')
        self.wipe = [(float(t), float(v)) for t, v in d.get('wipe', [])] or [(0.0, 0.5)]
        self.enter, self.enter_time = d.get('in', 'cut'), float(d.get('in_time', 0.5))
        self.leave, self.leave_time = d.get('out', 'cut'), float(d.get('out_time', 0.5))
        if self.show not in ('before', 'after', 'compare'):
            die(f'{self.name}: show is before, after or compare')
        if self.kind != 'capture' and self.show != 'after':
            die(f'{self.name}: only a capture has the original picture')
        if self.enter not in ('cut', 'fade', 'dissolve', 'flash', 'wipe') or self.leave not in ('cut', 'fade'):
            die(f'{self.name}: in is cut, fade, dissolve, flash or wipe; out is cut or fade')
        t = d.get('title', [])
        self.titles = [Title(x, self) for x in (t if isinstance(t, list) else [t])]
        self.start = 0.0


class ShotList:
    def __init__(self, path):
        try:
            with open(path, 'rb') as f:
                d = tomllib.load(f)
        except (OSError, tomllib.TOMLDecodeError) as e:
            die(f'{path}: {e}')
        v = d.get('video', {})
        self.fps, self.size = int(v.get('fps', 60)), v.get('size', '1920x1080')
        self.style, self.settings = d.get('style', {}), {**SETTINGS, **d.get('settings', {})}
        self.shots = [Shot(s, n) for n, s in enumerate(d.get('shot', []))]
        if not self.shots or len({s.name for s in self.shots}) != len(self.shots):
            die('no shot, or two with the same name')
        # Titles over several shots: [[title]] with `over`, the shot they begin in.
        self.titles = [(t.get('over', ''), Title(t, None)) for t in d.get('title', [])]
        for over, _ in self.titles:
            self.named([over])
        self.place()

    def named(self, names):
        for x in names:
            if x not in {s.name for s in self.shots}:
                die(f'no shot "{x}"')
        return [s for s in self.shots if s.name in names]

    def place(self):
        """Each shot's start (a dissolve or a wipe overlaps the shot before it)."""
        at = 0.0
        for n, s in enumerate(self.shots):
            if n and s.enter in ('dissolve', 'wipe'):
                at -= min(s.enter_time, self.shots[n - 1].length / 2)
            s.start = at
            at += s.length
        self.length = at


# ---------------------------------------------------------------- the camera
def curve(points, x):
    """Along the smooth curve through points (evenly apart), at x (0 the first, 1 the next...)."""
    i = min(int(x), len(points) - 2)
    u, last = x - i, len(points) - 1
    out = []
    for c in range(len(points[0])):
        l, m = points[i][c], points[i + 1][c]
        k = points[i - 1][c] if i else 2 * l - m
        n = points[i + 2][c] if i + 2 <= last else 2 * m - l
        out.append(0.5 * (2 * l + (m - k) * u + (2 * k - 5 * l + 4 * m - n) * u * u + (3 * l - k - 3 * m + n) * u ** 3))
    return out


def camera(app):
    """EP1ReTraced's camera now: eye, look at, field of view."""
    return [float(x) for x in app.send('camera').split()[1:8]]


def track_camera(app, shot, frames):
    """A camera a frame: along the race line (lap = [from, to] in 64ths of a lap, fractions and backwards too; racing takes
    1 to 2 s for each) or through given points (path = [[eye x, y, z, look at x, y, z(, fov)], ...])."""
    fov = float(shot.d.get('fov', 70))
    if 'path' in shot.d:
        points = [(list(map(float, p)) + [fov])[:7] for p in shot.d['path']]
        if len(points) < 2:
            die(f'{shot.name}: a path needs two points or more')
        return [curve(points, f / max(frames - 1, 1) * (len(points) - 1)) for f in range(frames)]
    a, b = (float(x) for x in shot.d.get('lap', [2, 4]))
    first, lift, known = math.floor(min(a, b)) - 1, float(shot.d.get('lift', 0)), []
    for n in range(first, math.ceil(max(a, b)) + 2):
        app.send(f'lap {n % 64}')
        p = camera(app)[:6]
        known.append([p[0], p[1] + lift, p[2], p[3], p[4] + lift, p[5], fov])
    return [curve(known, a + (b - a) * f / max(frames - 1, 1) - first) for f in range(frames)]


def read_flight(path):
    """A flight kept with L in EP1ReTraced on its own: what it was over, and [seconds, eye, forward, fov] a picture."""
    about, rows = {}, []
    with open(path, encoding='utf-8') as f:
        for line in f:
            key, *values = line.split() or ['']
            if key == 'at' and len(values) == 8:
                rows.append([float(x) for x in values])
            elif values:
                about[key] = values[0]
    if len(rows) < 2 or 'track' not in about:
        die(f'{path} holds no flight')
    return about, rows


def flight_camera(shot, rows, fps, frames):
    """The flight's camera, evenly timed, its shake evened out (smooth: seconds either side)."""
    times, by = [r[0] for r in rows], float(shot.d.get('smooth', 0.1))
    begin = times[0] + float(shot.d.get('at', 0))
    if begin + (frames - 1) / fps * shot.speed > times[-1] + 0.05:
        die(f'{shot.name}: the flight is shorter ({times[-1] - times[0]:.1f} s)')

    def at(t):
        i = min(max(bisect.bisect_right(times, t), 1), len(rows) - 1)
        u = min(max((t - times[i - 1]) / max(times[i] - times[i - 1], 1e-9), 0), 1)
        return [a + (b - a) * u for a, b in zip(rows[i - 1][1:], rows[i][1:])]

    offsets = [n / 8 for n in range(-8, 9)] if by > 0 else [0]
    weights = [math.exp(-4.5 * x * x) for x in offsets]
    out = []
    for f in range(frames):
        near = [at(begin + f / fps * shot.speed + x * by) for x in offsets]
        v = [sum(w * n[c] for w, n in zip(weights, near)) / sum(weights) for c in range(7)]
        k = 100 / math.sqrt(sum(x * x for x in v[3:6]))
        out.append(v[:3] + [v[c] + v[c + 3] * k for c in range(3)] + v[6:])
    return out


def orbit_camera(view, o, fps, frames):
    """From the game's view to a circle round the pod (orbit = { ... }): for a capture stopped at a frame."""
    eye, ahead = view[:3], [view[c + 3] - view[c] for c in range(3)]
    flat = math.hypot(ahead[0], ahead[2])
    forward = [ahead[0] / flat, 0, ahead[2] / flat]
    side = [-forward[2], 0, forward[0]]
    middle = [eye[c] + ahead[c] * o.get('around', 1.1) - (o.get('down', 0.25) if c == 1 else 0) for c in range(3)]
    hold, whole, points = o.get('hold', 0.25), frames / fps, []
    for n in range(61):
        t = min(max((n / 60 * whole - hold) / (whole - hold), 0), 1)
        x, k = math.radians(o.get('turn', 200) * smooth(t)), smooth(t / 0.45)
        circle = [middle[c] + o.get('radius', 1.3) * (side[c] * math.sin(x) - forward[c] * math.cos(x)) + (o.get('height', 0.3) if c == 1 else 0)
                  for c in range(3)]
        points.append([eye[c] + (circle[c] - eye[c]) * k for c in range(3)] +
                      [eye[c] + ahead[c] + (middle[c] - eye[c] - ahead[c]) * k for c in range(3)] + [view[6] + (o.get('fov', 50) - view[6]) * k])
    return points


# ---------------------------------------------------------------- the programs
def write_settings(name, section, settings):
    path = os.path.join(WORK, name)
    with open(path, 'w', encoding='utf-8') as f:
        f.write(f'[{section}]\n' + ''.join(f'{k} = {v}\n' for k, v in settings.items()))
    return path


class App:
    """An EP1ReTraced of our own, with its control channel on a port of its own; it takes no input."""

    def __init__(self, places, port, name, settings, mode, size, replay=None):
        self.port, self.log = port, os.path.join(WORK, name + '.log')
        ini = write_settings(name + '.ini', 'in the game' if replay else 'standalone', settings)
        line = [places.exe, '--settings', ini, '--control', str(port), '--' + mode, '--no-input', '--hidden', '--size', size]
        with open(self.log, 'w') as log:
            self.run = subprocess.Popen(line + (['--swe1r-replay', replay] if replay else []), cwd=os.path.dirname(places.exe),
                                        stdout=log, stderr=subprocess.STDOUT)
        for _ in range(240):
            if control.alive(port):
                return
            if self.run.poll() is not None:
                break
            time.sleep(0.25)
        self.close()
        die(f'EP1ReTraced did not start (its log: {self.log})')

    def send(self, text, timeout=120):
        answer = control.send(text, timeout, self.port)
        if not answer.startswith('ok'):
            raise RuntimeError(f'EP1ReTraced, "{text[:60]}": {answer} (its log: {self.log})')
        return answer

    def close(self):
        try:
            control.send('quit', 5, self.port)
        except OSError:
            pass
        try:
            self.run.wait(20)
        except subprocess.TimeoutExpired:
            self.run.terminate()


class Senders:
    """What sends the captures' pictures: each started once EP1ReTraced opens its pipe."""

    def __init__(self):
        self.waiting, self.problems, self.stop = [], [], threading.Event()
        self.thread = threading.Thread(target=self.work, daemon=True)

    def add(self, start):
        """start(pipe): sends the pictures, returns when done. The pipe's name in the script."""
        name = f'{os.getpid()}n{len(self.waiting)}'
        self.waiting.append((r'\\.\pipe\ep1retraced_movie_' + name, start))
        return name

    def work(self):
        k32, running = ctypes.WinDLL('kernel32'), []
        for pipe, start in self.waiting:
            while not k32.WaitNamedPipeW(ctypes.c_wchar_p(pipe), 50):  # (there and free; not connected to)
                if self.stop.wait(0.02):
                    return
            running.append(threading.Thread(target=self.send, args=(start, pipe), daemon=True))
            running[-1].start()
        for r in running:
            r.join(60)

    def send(self, start, pipe):
        try:
            start(pipe)
        except (Exception, SystemExit) as e:  # (said at the end: the video is not whole)
            self.problems.append(str(e))

    def done(self):
        self.stop.set()
        if self.thread.ident:
            self.thread.join()


# ---------------------------------------------------------------- the captures
class Captured:
    known = {}

    def __init__(self, places, shot):
        name = str(shot.d['capture'])
        self.path = os.path.join(places.captures, name if name.endswith('.swcap') else name + '.swcap')  # (a full path stays one)
        if not os.path.exists(self.path):
            die(f'{shot.name}: no capture {self.path}')
        if self.path not in self.known:
            self.known[self.path] = capinfo.Capture(self.path)
        self.cap, self.shot = self.known[self.path], shot
        at = shot.d.get('at', 0)
        times = [self.cap.time(i) for i in range(len(self.cap.frames))]
        self.index = bisect.bisect_left(times, at) if isinstance(at, float) else self.cap.find(str(at))
        if self.index is None or self.index >= len(times):
            die(f'{shot.name}: no {at} in {name}')
        self.begin, self.photo = times[self.index], bool(self.cap.flags(self.index) & capinfo.PHOTO)

    def pictures(self, side, fps, frames):
        """(the first recorded picture, the last, which one each frame of the video shows) for one side."""
        shown = [(g[0], g[2]) for g in self.cap.gfx if g[1] & 2 or bool(g[1] & 1) == (side == 'before')]
        times = [t for _, t in shown]
        due = [self.begin + f * self.shot.speed / fps for f in range(frames)]
        if not shown or due[-1] > times[-1] + 0.1:
            die(f'{self.shot.name}: the capture ends before the shot does')
        at = []
        for t in due:
            i = min(max(bisect.bisect_left(times, t), 1), len(times) - 1)
            at.append(i - (t - times[i - 1] < times[i] - t))
        return shown[at[0]][0], shown[at[-1]][0], [i - at[0] for i in at]


def play(places, captured, side, first, last, settings, mode, name):
    """What plays a capture through the mod's ddraw.dll, one side of it, into a pipe. The game is 32-bit, so its DLL is
    too: Windows' own 32-bit rundll32.exe calls its EP1ReTracedReplay."""
    folder = os.path.join(WORK, name)
    os.makedirs(os.path.join(folder, 'ep1-retraced'), exist_ok=True)
    dll = os.path.join(folder, 'player.dll')  # (a copy: its logs go beside it, not into the game)
    logs = [os.path.join(folder, 'ep1-retraced', x) for x in ('replay.log', 'ddraw.log')]
    shot = captured.shot

    def start(pipe):
        shutil.copyfile(places.dll, dll)
        for log in logs:
            if os.path.exists(log):
                os.remove(log)
        line = f'"{os.environ["WINDIR"]}\\SysWOW64\\rundll32.exe" "{dll}",EP1ReTracedReplay "{captured.path}" --export {first}-{last} --to {pipe}'
        if mode == 'hdr':
            line += f' --hdr --paper-white {PAPER_WHITE}'
        if not shot.d.get('hud', True):
            line += ' --no-hud'
        if side == 'after':
            ini = write_settings(name + '.ini', 'in the game', {**settings, 'gameHdr': int(mode == 'hdr')})
            line += f' --preroll {int(shot.d.get("preroll", 90))} --pt "{places.exe}" --pt-args "--settings {ini}"'
        subprocess.run(line)
        notes = [x.strip() for log in logs if os.path.exists(log) for x in open(log, errors='replace')]
        if not any('exported' in x and ', 0 without' in x for x in notes):
            raise RuntimeError(f'{shot.name}, {side}: ' + ' | '.join(notes[-3:]))

    return start


def fly_capture(places, captured, settings, mode, size, fps, frames, name, port):
    """What renders photo mode over a capture into a pipe: the camera flown then, or orbit = { ... } round the stopped race."""
    shot = captured.shot

    def start(pipe):
        app = App(places, port, name, {**settings, 'gameHdr': int(mode == 'hdr')}, mode, size, captured.path)
        try:
            preroll = int(shot.d.get('preroll', 90))
            if 'orbit' not in shot.d:
                app.send(f'filmreplay {pipe} {frames} {fps} {preroll} {captured.begin:.6f} {shot.speed} {shot.d.get("smooth", 0.1)}', 900)
                return
            for _ in range(240):
                if app.send(f'replay {captured.index}').split()[1:] == [str(captured.index), 'ready']:
                    break
                time.sleep(0.25)
            time.sleep(1)
            points = orbit_camera(camera(app), shot.d['orbit'], fps, frames)
            app.send(f'film {pipe} {frames} {fps} {preroll} ' + ' '.join('%.4f' % x for p in points for x in p), 900)
        finally:
            app.close()

    return start


# ---------------------------------------------------------------- the video
def changes(shot, fps, frames):
    """What changes during a shot: look = { a look's setting = a value, or [[seconds, value], ...] }, do = [[seconds, command], ...]."""
    out = [(round(t * fps), c) for t, c in shot.d.get('do', [])]
    for key, points in shot.d.get('look', {}).items():
        points, last = points if isinstance(points, list) else [[0, points]], None
        for f in range(frames):
            i = max(bisect.bisect_right([p[0] for p in points], f / fps) - 1, 0)
            v = points[i][1]
            if i + 1 < len(points):
                (t0, a), (t1, b) = points[i], points[i + 1]
                v = a + (b - a) * smooth((f / fps - t0) / (t1 - t0))
            line = f'look {key} {v:.4f}'
            if line != last:
                out.append((f, line))
                last = line
    return [f'do {f} {c}' for f, c in sorted(out, key=lambda x: x[0])]


def build(shots, places, mode, final, name):
    os.makedirs(WORK, exist_ok=True)
    os.makedirs(OUT, exist_ok=True)
    if control.alive(PORT):
        die('a movie is being made already')
    fps, size, senders = shots.fps, shots.size, Senders()
    count = lambda seconds: round(seconds * fps)
    clean = lambda t: t.replace('\n', '\\n').replace('\t', ' ')
    lines = [f'fps {fps}', f'codec {"h265" if final or mode == "hdr" else "h264"}', f'qp {14 if final else 19}', 'height 0']
    lines += [f'label {side}\t{clean(shots.style.get(side, text))}' for side, text in zip(SIDES, ('Original', 'Path traced'))]

    def title(t, start, kind):
        lines.append(f'title {count(start + t.at)} {count(t.time)} {count(t.fade)} {t.place} {t.size} {kind}\t{clean(t.text)}\t{clean(t.small)}')

    app = App(places, PORT, 'movie', shots.settings, mode, size)
    try:
        app.send('lamp')
        lamp = app.send('lamp') == 'ok on'  # (switched twice: as it was)
        for n, shot in enumerate(shots.shots):
            frames = count(shot.start + shot.length) - count(shot.start)
            for t in shot.titles:
                title(t, shot.start, shot.kind)
            for over, t in shots.titles:
                if over == shot.name:
                    title(t, shot.start, 'over')
            lines += [f'shot {shot.name}', f'frames {frames}', f'enter {shot.enter} {count(shot.enter_time)}', f'leave {shot.leave} {count(shot.leave_time)}']
            if shot.enter == 'wipe':
                lines.append('enterway ' + ' '.join(str(x) for x in shot.d.get('in_way', [1, 0.3, 0.12])))
            lines += changes(shot, fps, frames)
            if shot.kind == 'card':
                lines.append('card')
            elif shot.kind == 'capture':
                captured = Captured(places, shot)
                if captured.photo or 'orbit' in shot.d:
                    if shot.show != 'after':
                        die(f'{shot.name}: photo mode has no original picture')
                    lines.append(f'side after {size.replace("x", " ")} ' + senders.add(
                        fly_capture(places, captured, shots.settings, mode, size, fps, frames, f'photo{n}', PORT + 1 + n)))
                    lines.append('use after ' + ' '.join(map(str, range(frames))))
                    continue
                for side in SIDES if shot.show == 'compare' else (shot.show,):
                    first, last, which = captured.pictures(side, fps, frames)
                    lines.append(f'side {side} {captured.cap.width} {captured.cap.height} ' + senders.add(
                        play(places, captured, side, first, last, shots.settings, mode, f'player{n}_{side}')))
                    lines.append(f'use {side} ' + ' '.join(map(str, which)))
                if shot.show == 'compare':
                    lines += [f'wipe {t * fps:.2f} {v}' for t, v in shot.wipe]
                if 'soft' in shot.d:
                    lines.append('soft ' + ' '.join(map(str, shot.d['soft'])))
                lines.append(f'afterleft {int(shot.d.get("after_from", "left") == "left")}')
            else:
                want, model, pod = False, shot.d.get('track'), shot.d.get('pod', -1)
                if shot.kind == 'flight':
                    flight = str(shot.d['flight'])
                    about, rows = read_flight(os.path.join(places.flights, flight if flight.endswith('.flight') else flight + '.flight'))
                    model, pod, want = int(about['track']), int(about.get('pod', -1)), about.get('lamp') == '1'
                    if 'time' in about:
                        lines.append(f'do 0 look timeOfDay {about["time"]}')
                    way = flight_camera(shot, rows, fps, frames)
                else:
                    app.send(f'load {int(model)}')
                    way = track_camera(app, shot, frames)
                if want != lamp:
                    lines.append('do 0 lamp')
                    lamp = want
                lines += [f'track {int(model)} {int(pod)}', f'preroll {int(shot.d.get("preroll", 60))}']
                lines += ['c ' + ' '.join('%.5f' % x for x in c) for c in way]
        script, path = os.path.join(WORK, name + '.movie'), os.path.join(OUT, name + '.mp4')
        with open(script, 'w', encoding='utf-8', newline='\n') as f:
            f.write('\n'.join(lines) + '\n')
        part = os.path.join(OUT, name + '_making.mp4')
        if os.path.exists(part):
            os.remove(part)
        print(f'{shots.length:.1f} s of video, {size} at {fps}: this takes a while ({app.log} says how far it is)', flush=True)
        senders.thread.start()
        print(app.send(f'movie {script} {part}', 7200), flush=True)
    finally:
        senders.done()
        app.close()
    if senders.problems:
        die('the video is not whole: ' + '; '.join(senders.problems))
    os.replace(part, path)
    print(path)


PORT = 47833


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('what', choices=('list', 'build'))
    p.add_argument('shots', help='the shot list (.toml)')
    p.add_argument('--only', help='those shots alone, by name, commas between')
    p.add_argument('--size', help='e.g. 3840x2160')
    p.add_argument('--hdr', action='store_true')
    p.add_argument('--final', action='store_true')
    p.add_argument('--game', default='')
    a = p.parse_args()
    shots, name = ShotList(a.shots), os.path.splitext(os.path.basename(a.shots))[0]
    if a.only:
        shots.shots = shots.named(a.only.split(','))
        shots.titles = [t for t in shots.titles if t[0] in {s.name for s in shots.shots}]
        shots.place()
        name += '_part'
    shots.size = a.size or shots.size
    if not re.fullmatch(r'\d+x\d+', shots.size):
        die(f'size "{shots.size}"? (as 1920x1080)')
    if a.what == 'list':
        for s in shots.shots:
            what = s.kind if s.kind == 'card' else f'{s.kind} {s.d[s.kind]}'
            print(f'{s.start:6.2f} - {s.start + s.length:6.2f}  {s.name:14} {s.enter:8} {what}  {" / ".join(t.text for t in s.titles)}')
        print(f'{shots.length:.2f} s, {shots.size} at {shots.fps}')
        return
    try:
        build(shots, Places(a.game), 'hdr' if a.hdr else 'sdr', a.final, name + ('_hdr' if a.hdr else ''))
    except RuntimeError as e:
        die(str(e))


if __name__ == '__main__':
    main()
