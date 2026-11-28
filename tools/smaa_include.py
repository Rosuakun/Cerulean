"""Generate the SMAA shader string used by the upstream Vulkan renderer."""

from pathlib import Path
import sys


source, output = map(Path, sys.argv[1:])
shader = source.read_bytes().replace(b'\r', b'').decode('ascii', errors='replace')
with output.open('w', encoding='ascii', newline='\n') as stream:
    for line in shader.removesuffix('\n').split('\n'):
        escaped = line.replace('\ufffd', '?').replace('\\', '\\\\').replace('"', '\\"')
        stream.write(f'"{escaped}\\n"\n')
