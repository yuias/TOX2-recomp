"""Writes localvs-weapons.txt, the Local VS weapon table, from the player's own game files.

The table lists every weapon a character can be given on the Local VS screen: its item number, the character (or
Ludger's hammer or gun list), whether it is the starting weapon, its P. ATK and A. ATK, and its name. The names are game text, so the table is made on each player's
PC and never shipped.

Usage: python -I make_weapon_table.py --itmdb <weapon .ITMDB> --usrdir <install USRDIR> --out localvs-weapons.txt
  --itmdb   the weapon item database ($7CA3B20B.ITMDB) unpacked with TLTool
  --usrdir  the game's USRDIR (FILEHEADER.TOFHDB + TLFILE.TLDAT); the names come from its string table, which the
            English patch stores uncompressed
"""
import argparse
import struct

WEAPON_STRINGS = 0xF06A3597  # the string table holding STR_WEAPON_ITEM_*_NAME
FILE_ARRAY = 1754608  # BLJS10188 FILEHEADER file array start
RECORD = 0x6C
# Weapon type (from the ITEM_NO_<TYPE>_<NNN> key) -> weapon list: the character id (1 Jude .. 9 Ludger, whose list is
# his dual swords), then 10 Ludger's hammers and 11 his guns (kLudgerHammerList, kLudgerGunsList in the runtime).
CHARACTER_OF_TYPE = {'KNUCKLE': 1, 'SWORD': 2, 'BLADE': 3, 'WAND': 4, 'RAPIER': 5, 'STICK': 6, 'JSWORD': 7,
                     'CHARM': 8, 'DSWORD': 9, 'HAMMER': 10, 'GUN': 11}
P_ATK, A_ATK = 16, 17  # record words holding the weapon's P. ATK and A. ATK


def cstr(data, pos):
    return data[pos:data.index(b'\0', pos)].decode('utf-8', 'replace')


def weapon_names(usrdir):
    header = open(f'{usrdir}/FILEHEADER.TOFHDB', 'rb').read()
    count = struct.unpack('>I', header[12:16])[0]
    index = None
    for i in range(count):
        file_hash, idx = struct.unpack('>II', header[40 + i * 8:48 + i * 8])
        if file_hash == WEAPON_STRINGS:
            index = idx
    if index is None:
        raise SystemExit('weapon string table not found in FILEHEADER.TOFHDB')
    at = FILE_ARRAY + index * 40
    length, stored, offset = struct.unpack('>QQQ', header[at:at + 24])
    if length != stored:
        raise SystemExit('the weapon string table is compressed: apply the English patch first')
    with open(f'{usrdir}/TLFILE.TLDAT', 'rb') as archive:
        archive.seek(offset)
        data = archive.read(stored)
    names = {}
    for i in range(struct.unpack('>I', data[4:8])[0]):
        base = 8 + i * 8
        key, value = struct.unpack('>II', data[base:base + 8])
        if key and value:
            names[cstr(data, base + key)] = cstr(data, base + 4 + value)
    return names


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--itmdb', required=True)
    parser.add_argument('--usrdir', required=True)
    parser.add_argument('--out', default='localvs-weapons.txt')
    args = parser.parse_args()
    names = weapon_names(args.usrdir)
    data = open(args.itmdb, 'rb').read()
    lines = ['# Local VS weapons: <item number> <list> <start 1/0> <P. ATK>/<A. ATK> <name>. '
             'Made from your own game files.']
    for i in range(struct.unpack('>I', data[4:8])[0]):
        record = 8 + i * RECORD
        words = struct.unpack('>27I', data[record:record + RECORD])
        key = cstr(data, record + 4 + words[1])  # string offsets count from their own field
        name_key = cstr(data, record + 8 + words[2])
        parts = key.removeprefix('ITEM_NO_').split('_')
        character = CHARACTER_OF_TYPE.get(parts[0])
        # System and dummy copies (ITEM_NO_GUN_000_SYS, ITEM_NO_SWORD_000_DUMMY) are not real weapons.
        if character is None or len(parts) > 2 or (len(parts) == 2 and parts[1] in ('SYS', 'DUMMY')):
            continue
        start = 1 if len(parts) == 2 and parts[1] == '000' else 0
        lines.append(f'{words[0] & 0xFFFFFF:x} {character} {start} {words[P_ATK]}/{words[A_ATK]} '
                     f'{names.get(name_key, name_key)}')
    open(args.out, 'w', encoding='utf-8', newline='\n').write('\n'.join(lines) + '\n')
    print(f'{len(lines) - 1} weapons -> {args.out}')


if __name__ == '__main__':
    main()
