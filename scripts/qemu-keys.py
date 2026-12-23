#!/usr/bin/env python3
"""Drives a running QEMU through its monitor socket: types text, sends key combos, takes screenshots.

    qemu-system-x86_64 ... -monitor unix:mon.sock,server,nowait &
    scripts/qemu-keys.py mon.sock session.txt

session.txt, one command per line:
    wait 2.5              seconds
    type help\\n           text (\\n = Enter; ASCII letters, digits, space and common punctuation)
    key alt-shift         a QEMU sendkey combo
    shot out.ppm          screendump (PPM)
    mouse 640 400         move the pointer to a screen position (absolute: needs a tablet, e.g. virtio-tablet-pci)
    move 10 -5            move it relatively (PS/2 or USB mouse)
    goto 640 400          put the pointer at a screen position with small relative steps (mouse_move goes to
                          the PS/2 mouse, which loses big jumps): to the top-left corner first, then there
    click                 left button down and up (`click right`, `down`, `up` for dragging)
    hmp info …            any other monitor command
    quit                  stop QEMU (also done at the end)
"""
import socket
import sys
import time

NAMES = {' ': 'spc', '\n': 'ret', '-': 'minus', '=': 'equal', '.': 'dot', ',': 'comma', '/': 'slash',
         ';': 'semicolon', "'": 'apostrophe', '[': 'bracket_left', ']': 'bracket_right', '`': 'grave_accent',
         '\\': 'backslash'}
SHIFTED = {'?': 'slash', '!': '1', '@': '2', '#': '3', '$': '4', '%': '5', '^': '6', '&': '7', '*': '8',
           '(': '9', ')': '0', '_': 'minus', '+': 'equal', ':': 'semicolon', '"': 'apostrophe', '<': 'comma',
           '>': 'dot', '{': 'bracket_left', '}': 'bracket_right', '|': 'backslash', '~': 'grave_accent'}


def main():
    sock_path, script = sys.argv[1], sys.argv[2]
    s = socket.socket(socket.AF_UNIX)
    s.connect(sock_path)
    s.settimeout(0.2)
    time.sleep(0.3)

    def cmd(c):
        s.send((c + '\n').encode())
        time.sleep(0.06)
        try:
            return s.recv(65536).decode(errors='replace')
        except (BlockingIOError, socket.timeout):
            return ''

    def typ(text):
        for ch in text:
            if ch.isupper():
                cmd(f'sendkey shift-{ch.lower()}')
            elif ch in SHIFTED:
                cmd(f'sendkey shift-{SHIFTED[ch]}')
            else:
                cmd(f'sendkey {NAMES.get(ch, ch)}')

    for line in open(script, encoding='utf-8'):
        line = line.rstrip('\n')
        if not line:
            continue
        op, _, arg = line.partition(' ')
        if op == 'type':
            typ(arg.replace('\\n', '\n'))
        elif op == 'key':
            cmd(f'sendkey {arg}')
        elif op == 'wait':
            time.sleep(float(arg))
        elif op == 'shot':
            cmd(f'screendump {arg}')
            time.sleep(0.5)
        elif op == 'mouse':
            # With an absolute device (tablet) the monitor's mouse_move takes screen pixels.
            cmd(f'mouse_move {arg}')
        elif op == 'move':
            cmd(f'mouse_move {arg}')
        elif op == 'goto':
            x, y = (int(v) for v in arg.split())
            for _ in range(40):
                cmd('mouse_move -100 -100')
            while x > 0 or y > 0:
                dx, dy = min(x, 50), min(y, 50)
                cmd(f'mouse_move {dx} {dy}')
                x, y = x - dx, y - dy
        elif op in ('click', 'down', 'up'):
            mask = {'left': 1, 'right': 2, 'middle': 4}[arg or 'left']
            if op in ('click', 'down'):
                cmd(f'mouse_button {mask}')
            if op == 'click':
                time.sleep(0.08)
            if op in ('click', 'up'):
                cmd('mouse_button 0')
        elif op == 'hmp':
            print(cmd(arg), flush=True)  # the monitor's answer (info mice, info status…)
        elif op == 'quit':
            break
    cmd('quit')


if __name__ == '__main__':
    main()
