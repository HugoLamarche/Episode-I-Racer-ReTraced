"""EP1ReTraced's control channel (EP1ReTraced --control <port>, src/control.h): start EP1ReTraced, send it commands,
take pictures. Used by ep1retraced_mcp.py (the MCP server) and on the command line:

  python ep1retraced_control.py start [--data-set <name>] [--size 1280x720] [--model 129]
  python ep1retraced_control.py "load 129"            any command (EP1ReTraced's "help" lists them)
  python ep1retraced_control.py shot out.jpg [--share 100] [--settle 1.5] [--width 960]
  python ep1retraced_control.py compare out.jpg [--settle 1.5] [--width 640]   classic | path traced, side by side
  python ep1retraced_control.py stop

EP1ReTraced runs without taking input (--no-input), in SDR, with settings of its own.
"""
import os, socket, subprocess, sys, tempfile, time, shutil

PORT = 47801
REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), '..'))
EXE = os.environ.get('EP1RETRACED_EXE') or os.path.join(REPO, 'build', 'release', 'EP1ReTraced.exe')
WORK = os.path.join(tempfile.gettempdir(), 'ep1retraced_control')


def key(port):
    """The running EP1ReTraced's key (src/control.h): a client says it first."""
    with open(os.path.join(os.environ['LOCALAPPDATA'], 'EP1ReTraced', 'control-%d.key' % port), encoding='ascii') as f:
        return f.read().strip()


def send(command, timeout=60.0, port=None):
    """One command, its one-line answer."""
    port = port or PORT
    with socket.create_connection(('127.0.0.1', port), timeout=5.0) as s:
        s.settimeout(timeout)
        s.sendall(('key ' + key(port) + '\n' + command.strip() + '\n').encode('utf-8'))
        data = b''
        while not data.endswith(b'\n'):
            chunk = s.recv(65536)
            if not chunk:
                break
            data += chunk
    return data.decode('utf-8', 'replace').strip()


def alive(port=None):
    try:
        return send('ping', 5.0, port).startswith('ok')
    except OSError:
        return False


def start(data_set='', size='1280x720', model=None, exe=EXE):
    if alive():
        return 'already running: ' + send('ping')
    os.makedirs(WORK, exist_ok=True)
    settings = os.path.join(WORK, 'settings.ini')
    with open(settings, 'w') as f:
        f.write('[standalone]\n')
    args = [exe, '--settings', settings, '--control', str(PORT), '--sdr', '--no-input', '--size', size]
    if data_set:
        args += ['--data-set', data_set]
    if model is not None:
        args += ['--swe1r', str(model), '--swe1r-view-start']
    log = open(os.path.join(WORK, 'ep1retraced.log'), 'w')
    subprocess.Popen(args, cwd=os.path.dirname(exe), stdout=log, stderr=subprocess.STDOUT,
                     creationflags=getattr(subprocess, 'CREATE_NEW_PROCESS_GROUP', 0))
    for _ in range(120):
        time.sleep(0.5)
        if alive():
            return 'started: ' + send('ping')
    return 'error: EP1ReTraced did not answer (its log: %s)' % os.path.join(WORK, 'ep1retraced.log')


def stop():
    if not alive():
        return 'not running'
    try:
        send('quit', timeout=5.0)
    except OSError:
        pass
    for _ in range(40):
        time.sleep(0.25)
        if not alive():
            return 'stopped'
    return 'error: still running'


def _scale(png, out, width):
    """The picture at `width` (JPEG when out ends so), by ffmpeg; else the PNG as it is."""
    ffmpeg = shutil.which('ffmpeg')
    if not ffmpeg:
        shutil.copyfile(png, out)
        return out
    subprocess.run([ffmpeg, '-v', 'error', '-y', '-i', png, '-vf', 'scale=%d:-2' % width, '-q:v', '3', out], check=True)
    return out


def shot(out, share=None, settle=1.5, width=960):
    """A picture of what EP1ReTraced shows (share: 100 path traced, 0 classic), after it settles."""
    os.makedirs(WORK, exist_ok=True)
    if share is not None:
        send('share %g' % share)
    png = os.path.join(WORK, 'shot.png')
    answer = send('shot %s %g' % (png, settle), timeout=settle + 30)
    if not answer.startswith('ok'):
        return answer
    return _scale(png, out, width)


def compare(out, settle=1.5, width=640):
    """Classic | path traced, side by side (each `width` wide); path traced left on."""
    a = os.path.join(WORK, 'classic.png')
    b = os.path.join(WORK, 'pathtraced.png')
    send('share 0')
    r = send('shot %s 0.3' % a, timeout=30)
    if not r.startswith('ok'):
        return r
    send('share 100')
    r = send('shot %s %g' % (b, settle), timeout=settle + 30)
    if not r.startswith('ok'):
        return r
    ffmpeg = shutil.which('ffmpeg')
    if not ffmpeg:
        return b
    subprocess.run([ffmpeg, '-v', 'error', '-y', '-i', a, '-i', b, '-filter_complex',
                    '[0]scale=%d:-2[x];[1]scale=%d:-2[y];[x][y]hstack' % (width, width), '-q:v', '3', out], check=True)
    return out


def main(argv):
    if not argv:
        print(__doc__)
        return 1
    def opt(name, default):
        if name in argv:
            i = argv.index(name)
            return argv[i + 1]
        return default
    cmd = argv[0]
    if cmd == 'start':
        print(start(opt('--data-set', ''), opt('--size', '1280x720'), opt('--model', None)))
    elif cmd == 'stop':
        print(stop())
    elif cmd == 'shot':
        share = opt('--share', None)
        print(shot(argv[1], None if share is None else float(share), float(opt('--settle', 1.5)), int(opt('--width', 960))))
    elif cmd == 'compare':
        print(compare(argv[1], float(opt('--settle', 1.5)), int(opt('--width', 640))))
    else:
        print(send(' '.join(argv), timeout=120))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
