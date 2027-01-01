"""Where the test scripts find the games: opened in place, never copied.

find(name) takes the name used in tests/states.txt and tests/console/cases.txt
(the file name on the console) and returns the file on the PC: the user's
collection on G: first, else xbox64/Release/roms (games that exist only there).
Set H64_ROMS to use another collection folder.
"""
import os

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
COLLECTION = os.environ.get('H64_ROMS', r'G:\00 - Games\N64-roms')
LOCAL = os.path.join(ROOT, 'xbox64', 'Release', 'roms')
ROM_EXT = ('.z64', '.n64', '.v64', '.zip')

# Name in the test lists -> file in the collection (same ROM, checked by CRC-32).
IN_COLLECTION = {
    '007 - Tomorrow Never Dies 64.zip': '007 - Tomorrow Never Dies 64.zip',
    'B3313 (v0.7).zip': 'B3313 (v0.7).zip',
    'Banjo-Tooie (Europe).zip': 'Banjo-Tooie (Europe) (En,Fr,De,Es).zip',
    'Lylat Wars (E).zip': '51229.zip',
    'Mario Party 2 (E).zip': 'Mario Party 2 (Europe) (En,Fr,De,Es,It).zip',
    'Mario Party 2 (USA).zip': 'Mario Party 2 (USA).zip',
    'Pokemon Snap (Australia).zip': 'Pokemon Snap (Australia).zip',
    'Pokemon Snap (Europe).zip': 'Pokemon Snap (Europe).zip',
    'Pokemon Snap (Japan).zip': 'Pokemon Snap (Japan) (Wii Virtual Console).zip',
    'Pokemon Snap (Spain).zip': 'Pokemon Snap (Spain).zip',
    'ResidentEvil64 10-31-26 smooth.z64': 'ResidentEvil64 10-31-26 smooth.z64',
    'SSF2T 64.z64': 'SSF2T 64.z64',
    'Simpsons Arcade.z64': 'Simpsons Arcade.z64',
    'Street Fighter II Collection.z64': 'Street Fighter II Collection.z64',
    'TMNT Arcade Double Pack.z64': 'TMNT Arcade Double Pack.z64',
    'WWF Wrestlefest 64.z64': 'WWF Wrestlefest 64.z64',
    'Wild West Two-Pack.z64': 'Wild West Two-Pack.z64',
    'X-Men Arcade.z64': 'X-Men Arcade.z64',
    'xvsf64v1.3.z64': 'xvsf64v1.3.z64',
}


def find(name):
    """Path of a game on the PC; the path in xbox64/Release/roms when it is nowhere (callers test it)."""
    path = os.path.join(COLLECTION, IN_COLLECTION.get(name, name))
    return path if os.path.isfile(path) else os.path.join(LOCAL, name)


def all_roms():
    """(name, path) of every game the test lists know, sorted by name."""
    names = set(IN_COLLECTION)
    if os.path.isdir(LOCAL):
        names.update(f for f in os.listdir(LOCAL) if f.lower().endswith(ROM_EXT))
    return [(n, find(n)) for n in sorted(names) if os.path.isfile(find(n))]
