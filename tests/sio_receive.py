"""Exercise malformed Atari write frames through the PC NetSIO transport."""
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile


def receive():
    while True:
        data, address = hub.recvfrom(1024)
        if data[0] in (0xc2, 0xc4):
            hub.sendto(bytes([data[0] + 1]), address)
        elif data[0] == 0xc6:
            hub.sendto(b'\xc7\x64', address)
        elif data[0] in (0xc1, 0x81, 2):
            return data, address


def malformed(device, command, length, unit):
    frame = bytes([device, command, length, unit])
    checksum = sum(frame)
    checksum = (checksum & 255) + (checksum >> 8)
    for size in (2, length, length + 1):
        hub.sendto(b'\x11', peer)
        hub.sendto(b'\x02' + frame + bytes([checksum, 0]), peer)
        hub.sendto(b'\x18\x01', peer)
        assert receive()[0] == bytes([0x81, 1, 1, 65, length + 1, 0])
        # Missing payload bytes, missing checksum, then an incorrect checksum.
        hub.sendto(b'\x02' + bytes(size - 1) + b'\x01\x00', peer)
        assert receive()[0] == b'\x02E'


with tempfile.TemporaryDirectory() as root, socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as hub:
    hub.bind(('127.0.0.1', 0))
    hub.settimeout(4)
    config = Path(root) / 'test.ini'
    config.write_text('[General]\nconfigenabled=0\n[ENABLE]\nenable_pclink=1\n'
                      f'[BOIP]\nenabled=1\nhost=127.0.0.1\nport={hub.getsockname()[1]}\n')
    env = {k: v for k, v in os.environ.items() if not k.startswith('FUJINET_')}
    proc = subprocess.Popen([sys.argv[1], '-c', str(config), '-s', root], cwd=root, env=env)
    try:
        connected, peer = receive()
        assert connected == b'\xc1'
        hub.sendto(b'\xc7\x64', peer)
        malformed(0x6f, ord('P'), 4, 1)
        malformed(0x40, ord('W'), 40, 0)
    finally:
        proc.terminate()
        try:
            proc.wait(3)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
