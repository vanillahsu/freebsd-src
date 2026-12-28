#!/usr/bin/env python3
"""The official packages for build-image.sh -A -P.  Runs on the computer that
makes the image and installs nothing there.

usage: packages.py list  DIR            what "fetch" would download, and its size
       packages.py fetch DIR            download the packages to DIR
       packages.py link  DIR OUT        check them and link them into OUT
       packages.py unpack FILE OUT ...  used by packages.sh

DIR/packagesite.pkg is the catalogue of the repository.  "list" and "fetch"
download it when it is missing; remove it to get newer packages.  Its signature
is checked with the key in share/keys/pkg, each package with the catalogue.
"""
import hashlib, json, os, re, shutil, subprocess, sys, tarfile, tempfile
from pathlib import Path
from urllib.parse import quote

HERE = Path(__file__).resolve().parent
SRC = HERE.parents[2]
URL = os.environ.get('PKG_URL',
    'https://pkg.freebsd.org/FreeBSD:16:aarch64/latest')

def die(text):
    sys.exit('packages.py: ' + text)

def curl(url, out):
    new = Path(str(out) + '.new')
    r = subprocess.run(['curl', '-fsS', '--retry', '3', '-o', new, url])
    if r.returncode:
        new.unlink(missing_ok=True)
        die('cannot download ' + url)
    new.rename(out)

def catalogue(d):
    with tempfile.TemporaryDirectory() as t:
        names = ['packagesite.yaml' + x for x in ('', '.sig', '.pub')]
        if subprocess.run(['tar', '-xf', d / 'packagesite.pkg', '-C', t,
            *names]).returncode:
            die('cannot read packagesite.pkg')
        data, sig, pub = (Path(t, n) for n in names)
        trusted = ''.join(p.read_text() for p in
            (SRC / 'share/keys/pkg/trusted').glob('pkg.freebsd.org.*'))
        if hashlib.sha256(pub.read_bytes()).hexdigest() not in \
            re.findall(r'fingerprint: "([0-9a-f]{64})"', trusted):
            die('the catalogue has an unknown key')
        text = data.read_bytes()
        # The signature is that of the checksum in letters.
        Path(t, 'sum').write_text(hashlib.sha256(text).hexdigest())
        r = subprocess.run(['openssl', 'dgst', '-sha256', '-verify', pub,
            '-signature', sig, Path(t, 'sum')], capture_output=True)
        if r.returncode:
            die('the catalogue has a wrong signature')
    by = {}
    for line in text.splitlines():
        p = json.loads(line)
        by.setdefault(p['name'], []).append(p)
    return by

def wanted(by):
    """The packages of packages.list and all that they need"""
    todo = [(w, None) for w in (l.split('#')[0].strip() for l in
        (HERE / 'packages.list').read_text().splitlines()) if w]
    found = {}
    while todo:
        name, version = todo.pop()
        if name in found:
            continue
        ps = [p for p in by.get(name, []) if version in (None, p['version'])]
        if len(ps) != 1:
            die(f'{len(ps)} packages {name} {version or ""} in the catalogue')
        p = found[name] = ps[0]
        if not re.fullmatch(r'[\w.+,-]+', p['name'] + p['version']):
            die('a strange name: ' + p['name'])
        todo += [(n, d['version']) for n, d in p.get('deps', {}).items()]
    return [found[n] for n in sorted(found)]

def checksum(path):
    """As pkg(8) writes it: type 2, BLAKE2b in its own base 32"""
    h = hashlib.blake2b()
    with open(path, 'rb') as f:
        while b := f.read(1 << 20):
            h.update(b)
    n = int.from_bytes(h.digest(), 'little')
    return '2$' + ''.join('ybndrfg8ejkmcpqxot1uwisza345h769'[n >> 5 * i & 31]
        for i in range(103))

def file(p):
    return f"{p['name']}-{p['version']}.pkg"

def good(d, p):
    f = d / 'All' / file(p)
    return f.is_file() and f.stat().st_size == p['pkgsize'] and \
        checksum(f) == p['sum']

def vis(name):
    return ''.join(chr(b) if 33 <= b < 127 and chr(b) not in '\\#*?['
        else f'\\{b:03o}' for b in os.fsencode(name))

def unpack(archive, out, dest):
    """Takes what packages-vm.sh has made apart.  Many names differ in upper and
    lower case only, which the disk of a Mac cannot store: the files get numbers,
    and the list OUT/METALOG for makefs(8) tells which is which.  Only the
    settings, which are few, go into the tree DEST itself; OUT/METALOG.tree has
    their lines."""
    blobs = out / 'files'
    blobs.mkdir()
    # tarfile of older Pythons knows no zstd, tar does.
    tar = subprocess.Popen(['tar', '--format', 'pax', '-cf', '-',
        '@' + str(archive)], stdout=subprocess.PIPE)
    new = None
    entries, inode, accounts, var = [], {}, {}, []
    with tarfile.open(fileobj=tar.stdout, mode='r|') as t:
        for m in t:
            name = m.name.removeprefix('./').rstrip('/')
            if name == 'NEW':	# comes first
                new = set(t.extractfile(m).read().decode().splitlines())
                continue
            if name.startswith('ACCOUNTS/'):
                accounts[name[9:]] = t.extractfile(m).read().decode()
                continue
            if vis(name) not in new:
                continue
            new.remove(vis(name))
            if '..' in name.split('/'):
                die('a strange name: ' + name)
            where = name
            if name == 'var/db/pkg' or name.startswith('var/db/pkg/'):
                where = 'usr/local/share/pkgdb' + name[10:]
            elif not name.startswith(('usr/local/', 'var/')):
                die('the packages change /' + name)
            tree = where.startswith(('usr/local/etc/', 'var/'))
            line = f'./{vis(where)} uid={m.uid} gid={m.gid} mode={m.mode:04o}'
            # All digits: the font cache is only valid for the exact time.
            s, _, ns = m.pax_headers.get('mtime', str(int(m.mtime))).partition('.')
            time = f' time={s}.{ns[:9]:0<9}'
            if m.isdir():
                line += ' type=dir'
                if tree:
                    if (dest / where).exists():
                        continue
                    (dest / where).mkdir(parents=True)
                    if where.startswith('var/'):
                        var.append(line.replace('./var/', './', 1))
            elif m.issym():
                line += ' type=link link=' + vis(m.linkname)
                if tree:
                    (dest / where).symlink_to(m.linkname)
            elif m.isreg() or m.islnk():
                if m.islnk():
                    first = m.linkname.removeprefix('./')
                    if first not in inode:
                        die(f'{name} is a link to {first}, which is not new')
                    data = inode[first]
                else:
                    data = None
                if tree:
                    f = dest / where
                    if f.exists():
                        die(f'/{where} exists already')
                    line += ' type=file'
                else:
                    f = blobs / str(len(entries))
                    line += f' type=file contents={f}'	# not decoded by makefs
                if data:
                    os.link(data, f)
                else:
                    with open(f, 'wb') as o:
                        shutil.copyfileobj(t.extractfile(m), o)
                    os.utime(f, (m.mtime, m.mtime))
                inode[name] = f
            else:
                die(f'{name} is neither a file, a directory nor a link')
            entries.append((where.split('/'), tree, line, time))
    if tar.wait():
        die('cannot read ' + str(archive))
    if new is None or new:
        die('not in the archive: ' + ' '.join(sorted(new or ['NEW'])[:5]))
    if set(accounts) != {'master.passwd', 'group', 'members'}:
        die('the accounts are missing')
    entries.sort()	# a directory comes before its contents
    (out / 'METALOG').write_text(''.join(
        l + t + '\n' for _, tree, l, t in entries if not tree))
    (out / 'METALOG.tree').write_text(''.join(
        l + '\n' for _, tree, l, _ in entries if tree))
    # mtree(8) wants every directory above, too.  These are on each system.
    have = {l.split()[0] for l in var}
    for l in list(have):
        above = l.split('/')[:-1]
        while above:
            if (n := '/'.join(above)) not in have:
                have.add(n)
                var.append(n + ' type=dir')
            above.pop()
    (out / 'var.mtree').write_text('#mtree\n' + ''.join(
        l + '\n' for l in sorted(var, key=lambda l: l.split()[0].split('/'))))
    # New members of the groups of the system, one "group user" per line
    users = {l.split(':')[0] for l in accounts['master.passwd'].splitlines()}
    for l in accounts['members'].splitlines():
        if len(l.split(' ')) != 2 or l.split(' ')[1] not in users or \
            l.split(' ')[0] in ('wheel', 'operator'):
            die('a strange member of a group: ' + l)
    (out / 'members').write_text(accounts['members'])
    for n, columns in ('master.passwd', 10), ('group', 4):
        for l in accounts[n].splitlines():
            c = l.split(':')
            if len(c) != columns or not 0 < int(c[2]) < 1000:
                die('a strange account: ' + l)
        (out / n).write_text(accounts[n])

def main():
    a = sys.argv[1:]
    if a[:1] == ['unpack'] and len(a) == 4:
        return unpack(*map(Path, a[1:]))
    if not (a[:1] in (['list'], ['fetch']) and len(a) == 2 or
        a[:1] == ['link'] and len(a) == 3):
        sys.exit(__doc__)
    d = Path(a[1])
    if a[0] != 'link' and not (d / 'packagesite.pkg').exists():
        d.mkdir(parents=True, exist_ok=True)
        curl(URL + '/packagesite.pkg', d / 'packagesite.pkg')
    if not (d / 'packagesite.pkg').exists():
        die(f'no packages in {d}, run: packages.py fetch {d}')
    ps = wanted(catalogue(d))
    if a[0] == 'list':
        missing = [p for p in ps if not good(d, p)]
        for p in missing:
            print(f"{p['pkgsize'] / 1024:10.1f} KiB  {p['name']}  {p['version']}")
        print(f'{len(ps)} packages, {len(missing)} to download, '
            f"{sum(p['pkgsize'] for p in missing) / 2**20:.1f} MiB, "
            f"installed {sum(p['flatsize'] for p in ps) / 2**20:.0f} MiB")
    elif a[0] == 'fetch':
        (d / 'All').mkdir(exist_ok=True)
        for p in ps:
            if not good(d, p):
                print(file(p))
                curl(f'{URL}/All/{quote(file(p))}', d / 'All' / file(p))
                if not good(d, p):
                    die(f'{file(p)} is not that of the catalogue')
    else:
        out = Path(a[2])
        for p in ps:
            if not good(d, p):
                die(f'{file(p)} is missing or wrong, run: packages.py fetch {d}')
            try:
                os.link(d / 'All' / file(p), out / file(p))
            except OSError:	# another disk
                shutil.copyfile(d / 'All' / file(p), out / file(p))
        roots = [l.split('#')[0].strip() for l in
            (HERE / 'packages.list').read_text().splitlines()]
        (out / 'ROOTS').write_text(''.join(
            file(p) + '\n' for p in ps if p['name'] in roots))
        # Identifies this set
        print(hashlib.sha256('\n'.join(p['sum'] for p in ps).encode())
            .hexdigest()[:16])

main()
