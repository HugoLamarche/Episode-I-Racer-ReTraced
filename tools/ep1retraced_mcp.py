"""An MCP server (stdio, JSON-RPC 2.0) for EP1ReTraced's control channel: start EP1ReTraced, send it commands,
see its picture. To use it, give a tool client this command: python tools/ep1retraced_mcp.py

Tools: ep1retraced_start, ep1retraced_stop, ep1retraced_command (any command of the channel), ep1retraced_screenshot (the picture, as
an image), ep1retraced_compare (classic | path traced side by side, as an image).
"""
import base64, json, os, sys, tempfile

sys.path.insert(0, os.path.dirname(__file__))
import ep1retraced_control as pc  # noqa: E402

COMMANDS = ('ping, load <model>, view <0-3|start>, camera [ex ey ez lx ly lz [fov]], share <0-100>, pick <x> <y>, point <x> <y>, '
            'grid [n], find <texture> [n], textures, texture <t> [set <json>|own <json>|reset], presets, preset <name> [set <json>|base <preset|none>|rename <new>|back|delete] (a name with spaces in double quotes), '
            'link <preset> <t,...>, unlink <t,...>, look [key value], lights [set a;b], looksave default|planet|track, '
            'save, stats, quit')

TOOLS = [
    {'name': 'ep1retraced_start', 'description': 'Start EP1ReTraced on its own with the control channel (no input taken, SDR).',
     'inputSchema': {'type': 'object', 'properties': {
         'data_set': {'type': 'string', 'description': 'another data set: a folder in data\\ ("" the main set)', 'default': ''},
         'size': {'type': 'string', 'default': '1280x720'},
         'model': {'type': 'integer', 'description': 'a track to load first'}}}},
    {'name': 'ep1retraced_stop', 'description': 'Quit EP1ReTraced.', 'inputSchema': {'type': 'object', 'properties': {}}},
    {'name': 'ep1retraced_command', 'description': 'Send one command to EP1ReTraced and get its answer. Commands: ' + COMMANDS,
     'inputSchema': {'type': 'object', 'properties': {'command': {'type': 'string'}}, 'required': ['command']}},
    {'name': 'ep1retraced_screenshot', 'description': "EP1ReTraced's picture now, after it settles (share: 100 path traced, 0 classic).",
     'inputSchema': {'type': 'object', 'properties': {
         'share': {'type': 'number'}, 'settle': {'type': 'number', 'default': 1.5}, 'width': {'type': 'integer', 'default': 960}}}},
    {'name': 'ep1retraced_compare', 'description': 'Classic | path traced side by side, as one image (path traced left on).',
     'inputSchema': {'type': 'object', 'properties': {
         'settle': {'type': 'number', 'default': 1.5}, 'width': {'type': 'integer', 'default': 640}}}},
]


def image(path):
    with open(path, 'rb') as f:
        data = base64.b64encode(f.read()).decode('ascii')
    return {'type': 'image', 'data': data, 'mimeType': 'image/jpeg' if path.endswith('.jpg') else 'image/png'}


def call(name, args):
    work = os.path.join(tempfile.gettempdir(), 'ep1retraced_control')
    os.makedirs(work, exist_ok=True)
    if name == 'ep1retraced_start':
        return [{'type': 'text', 'text': pc.start(args.get('data_set', ''), args.get('size', '1280x720'), args.get('model'))}]
    if name == 'ep1retraced_stop':
        return [{'type': 'text', 'text': pc.stop()}]
    if name == 'ep1retraced_command':
        return [{'type': 'text', 'text': pc.send(args['command'], timeout=120)}]
    if name == 'ep1retraced_screenshot':
        out = pc.shot(os.path.join(work, 'mcp_shot.jpg'), args.get('share'), float(args.get('settle', 1.5)), int(args.get('width', 960)))
        return [image(out)] if os.path.exists(str(out)) else [{'type': 'text', 'text': str(out)}]
    if name == 'ep1retraced_compare':
        out = pc.compare(os.path.join(work, 'mcp_compare.jpg'), float(args.get('settle', 1.5)), int(args.get('width', 640)))
        return [image(out)] if os.path.exists(str(out)) else [{'type': 'text', 'text': str(out)}]
    raise ValueError('unknown tool ' + name)


def main():
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            msg = json.loads(line)
        except ValueError:
            continue
        mid, method = msg.get('id'), msg.get('method')
        if mid is None:
            continue  # (a notification)
        try:
            if method == 'initialize':
                result = {'protocolVersion': msg.get('params', {}).get('protocolVersion', '2024-11-05'),
                          'capabilities': {'tools': {}}, 'serverInfo': {'name': 'ep1retraced', 'version': '1'}}
            elif method == 'tools/list':
                result = {'tools': TOOLS}
            elif method == 'tools/call':
                p = msg.get('params', {})
                try:
                    result = {'content': call(p.get('name'), p.get('arguments') or {})}
                except Exception as e:  # (the tool failed: said in its result)
                    result = {'content': [{'type': 'text', 'text': 'error: %s' % e}], 'isError': True}
            elif method == 'ping':
                result = {}
            else:
                raise LookupError(method)
            reply = {'jsonrpc': '2.0', 'id': mid, 'result': result}
        except LookupError:
            reply = {'jsonrpc': '2.0', 'id': mid, 'error': {'code': -32601, 'message': 'no such method'}}
        sys.stdout.write(json.dumps(reply) + '\n')
        sys.stdout.flush()


if __name__ == '__main__':
    main()
