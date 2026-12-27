#!/usr/bin/env python3
#
# SPDX-License-Identifier: BSD-2-Clause
#
# Generates the C code of Wayland protocols, to build Mesa on a host that has
# no wayland-scanner.  The code is that of wayland-scanner 1.26.0 without the
# comments: compared for wayland.xml and all files of wayland-protocols 1.49.
# usage: wayland-scanner.py [--include-core-only]
#            client-header | server-header | private-code | public-code IN OUT
import re
import sys
import xml.etree.ElementTree as ET

VERSION = '1.26.0'
SIGNATURE = {'int': 'i', 'uint': 'u', 'fixed': 'f', 'string': 's',
             'object': 'o', 'array': 'a', 'fd': 'h', 'new_id': 'n'}
CTYPE = {'int': 'int32_t ', 'uint': 'uint32_t ', 'fixed': 'wl_fixed_t ',
         'string': 'const char *', 'array': 'struct wl_array *',
         'fd': 'int32_t '}


class Arg:
    def __init__(self, e):
        self.name = e.get('name')
        self.type = e.get('type')
        self.iface = e.get('interface')
        self.nullable = e.get('allow-null') == 'true'
        if self.type not in SIGNATURE:
            sys.exit(f'unknown type {self.type}')

    def signature(self):
        if self.type == 'new_id' and not self.iface:
            return 'sun'
        return ('?' if self.nullable else '') + SIGNATURE[self.type]

    def ctype(self):
        """The type for a client"""
        if self.type in ('object', 'new_id'):
            return f'struct {self.iface} *' if self.iface else 'void *'
        return CTYPE[self.type]


class Message:
    def __init__(self, e):
        self.name = e.get('name')
        self.destructor = e.get('type') == 'destructor'
        self.since = int(e.get('since', '1'))
        self.args = [Arg(a) for a in e.findall('arg')]
        self.new = [a for a in self.args if a.type == 'new_id']
        self.typed = any(a.iface for a in self.args
                         if a.type in ('object', 'new_id'))


class Interface:
    def __init__(self, e):
        self.name = e.get('name')
        self.version = int(e.get('version'))
        self.requests = [Message(m) for m in e.findall('request')]
        self.events = [Message(m) for m in e.findall('event')]
        self.enums = e.findall('enum')


class Protocol:
    def __init__(self, path):
        root = ET.parse(path).getroot()
        self.name = root.get('name')
        self.ifaces = [Interface(i) for i in root.findall('interface')]

    def messages(self):
        for i in self.ifaces:
            yield from i.requests
            yield from i.events

    def types(self):
        return {a.iface for m in self.messages() for a in m.args
                if a.type in ('object', 'new_id') and a.iface}


def code(p, private):
    out = ['#include <stdbool.h>', '#include <stdlib.h>',
           '#include <stdint.h>', '#include "wayland-util.h"', '']
    vis = 'WL_EXPORT '
    if private:
        vis = 'WL_PRIVATE '
        out += ['#ifndef __has_attribute', '# define __has_attribute(x) 0',
                '#endif', '',
                '#if (__has_attribute(visibility) || defined(__GNUC__) && '
                '__GNUC__ >= 4)',
                '#define WL_PRIVATE __attribute__ ((visibility("hidden")))',
                '#else', '#define WL_PRIVATE', '#endif', '']
    out += [f'extern const struct wl_interface {t}_interface;'
            for t in sorted(p.types())]
    # Messages without interfaces share the first entries, which are NULL.
    run = max([len(m.args) for m in p.messages() if not m.typed], default=0)
    table = ['NULL'] * run
    for m in p.messages():
        m.index = 0
        if m.typed:
            m.index = len(table)
            table += [f'&{a.iface}_interface' if a.iface and
                      a.type in ('object', 'new_id') else 'NULL'
                      for a in m.args]
    prefix = p.name.replace('-', '_')
    out += ['', f'static const struct wl_interface *{prefix}_types[] = {{']
    out += [f'\t{t},' for t in table] + ['};', '']
    for i in p.ifaces:
        for kind, msgs in ('requests', i.requests), ('events', i.events):
            if not msgs:
                continue
            out.append(f'static const struct wl_message {i.name}_{kind}[] '
                       '= {')
            for m in msgs:
                sig = (str(m.since) if m.since > 1 else '') + \
                    ''.join(a.signature() for a in m.args)
                out.append(f'\t{{ "{m.name}", "{sig}", '
                           f'{prefix}_types + {m.index} }},')
            out += ['};', '']
        out += [f'{vis}const struct wl_interface {i.name}_interface = {{',
                f'\t"{i.name}", {i.version},']
        for kind, msgs in ('requests', i.requests), ('events', i.events):
            out.append(f'\t{len(msgs)}, {i.name}_{kind},' if msgs
                       else '\t0, NULL,')
        out += ['};', '']
    return out


def enums(i, server):
    out = []
    for e in i.enums:
        name = f'{i.name}_{e.get("name")}'
        up = name.upper()
        bits = e.get('bitfield') == 'true'
        entries = [(f'{up}_{x.get("name").upper()}', x.get('value'),
                    int(x.get('since', '1')))
                   for x in e.findall('entry')]
        out += [f'#ifndef {up}_ENUM', f'#define {up}_ENUM', f'enum {name} {{']
        out += [f'\t{n} = {v},' for n, v, _ in entries] + ['};']
        out += [f'#define {n}_SINCE_VERSION {s}'
                for n, _, s in entries if s > 1]
        out += ['#endif', '']
        if not server:
            continue
        out += [f'#ifndef {up}_ENUM_IS_VALID',
                f'#define {up}_ENUM_IS_VALID', 'static inline bool',
                f'{name}_is_valid(uint32_t value, uint32_t version) {{']
        cond = [f'version >= {s}' for *_, s in entries]
        if bits:
            out.append('\tuint32_t valid = 0;')
            for (n, *_), c in zip(entries, cond):
                out += [f'\tif ({c})', f'\t\tvalid |= {n};']
            out += ['\treturn (value & ~valid) == 0;', '}']
        else:
            out.append('\tswitch (value) {')
            for (n, *_), c in zip(entries, cond):
                out += [f'\tcase {n}:', f'\t\treturn {c};']
            out += ['\tdefault:', '\t\treturn false;', '\t}', '}']
        out += ['#endif', '']
    return out


def callbacks(name, msgs, first, args):
    """A structure of function pointers"""
    out = [f'struct {name} {{']
    for m in msgs:
        lines = first + [a for x in m.args for a in args(x)]
        out.append(f'\tvoid (*{m.name})(' + ',\n\t\t'.join(lines) + ');')
    return out + ['};', '']


def since(i):
    return [f'#define {i.name}_{m.name}'.upper().replace('#DEFINE', '#define')
            + f'_SINCE_VERSION {m.since}' for m in i.events + i.requests]


def opcodes(i, msgs):
    return [f'#define {i.name.upper()}_{m.name.upper()} {n}'
            for n, m in enumerate(msgs)]


def request(i, m):
    n = i.name
    if len(m.new) > 1:
        return []
    new = m.new[0] if m.new else None
    ret = 'void '
    if new:
        ret = f'struct {new.iface} *' if new.iface else 'void *'
    params = [f'struct {n} *{n}']
    values = []
    for a in m.args:
        if a is not new:
            params.append(f'{a.ctype()}{a.name}')
            values.append(a.name)
        elif a.iface:
            values.append('NULL')
        else:
            params += ['const struct wl_interface *interface',
                       'uint32_t version']
            values += ['interface->name', 'version', 'NULL']
    version = f'wl_proxy_get_version((struct wl_proxy *) {n})'
    iface = 'NULL'
    if new:
        iface = f'&{new.iface}_interface' if new.iface else 'interface'
        version = version if new.iface else 'version'
    flag = 'WL_MARSHAL_FLAG_DESTROY' if m.destructor else '0'
    out = [f'static inline {ret}'.rstrip(),
           f'{n}_{m.name}({", ".join(params)})', '{']
    if new:
        out += [f'\tstruct wl_proxy *{new.name};', '']
    out += [('\t' + (f'{new.name} = ' if new else '') +
             f'wl_proxy_marshal_flags((struct wl_proxy *) {n},'),
            '\t\t ' + ', '.join([f'{n}_{m.name}'.upper(), iface, version,
                                 flag] + values) + ');']
    if new:
        out += ['', f'\treturn ({ret}) {new.name};']
    return out + ['}', '']


def client(i):
    n = i.name
    out = []
    if i.events:
        out += callbacks(f'{n}_listener', i.events,
                         ['void *data', f'struct {n} *{n}'],
                         lambda a: [f'{a.ctype()}{a.name}'])
        out += ['static inline int',
                f'{n}_add_listener(struct {n} *{n},',
                f'\t\t\t const struct {n}_listener *listener, void *data)',
                '{',
                f'\treturn wl_proxy_add_listener((struct wl_proxy *) {n},',
                '\t\t\t\t     (void (**)(void)) listener, data);', '}', '']
    out += opcodes(i, i.requests) + since(i)
    out += ['', 'static inline void',
            f'{n}_set_user_data(struct {n} *{n}, void *user_data)', '{',
            f'\twl_proxy_set_user_data((struct wl_proxy *) {n}, user_data);',
            '}', '', 'static inline void *',
            f'{n}_get_user_data(struct {n} *{n})', '{',
            f'\treturn wl_proxy_get_user_data((struct wl_proxy *) {n});', '}',
            '', 'static inline uint32_t', f'{n}_get_version(struct {n} *{n})',
            '{', f'\treturn wl_proxy_get_version((struct wl_proxy *) {n});',
            '}', '']
    if n != 'wl_display' and all(m.name != 'destroy' for m in i.requests):
        out += ['static inline void', f'{n}_destroy(struct {n} *{n})', '{',
                f'\twl_proxy_destroy((struct wl_proxy *) {n});', '}', '']
    for m in i.requests:
        out += request(i, m)
    return out


def server(i):
    def handler(a):
        if a.type == 'object':
            return [f'struct wl_resource *{a.name}']
        if a.type == 'new_id':
            return [('' if a.iface else
                     'const char *interface, uint32_t version, ') +
                    f'uint32_t {a.name}']
        return [f'{CTYPE[a.type]}{a.name}']

    out = []
    if i.requests:
        out += callbacks(f'{i.name}_interface', i.requests,
                         ['struct wl_client *client',
                          'struct wl_resource *resource'], handler)
    out += opcodes(i, i.events) + since(i) + ['']
    if i.name == 'wl_display':
        return out
    for m in i.events:
        params = ['struct wl_resource *resource_']
        for a in m.args:
            t = CTYPE.get(a.type, 'struct wl_resource *')
            params.append(f'{t}{a.name}')
        values = ['resource_', f'{i.name}_{m.name}'.upper()] + \
            [a.name for a in m.args]
        out += ['static inline void',
                f'{i.name}_send_{m.name}({", ".join(params)})', '{',
                f'\twl_resource_post_event({", ".join(values)});', '}', '']
    return out


def header(p, is_server, core):
    side = 'server' if is_server else 'client'
    guard = f'{p.name}_{side}_protocol_h'.upper().replace('-', '_')
    out = [f'#ifndef {guard}', f'#define {guard}', '', '#include <stdint.h>',
           '#include <stddef.h>',
           f'#include "wayland-{side}{"-core" if core else ""}.h"', '',
           '#ifdef  __cplusplus', 'extern "C" {', '#endif', '']
    if is_server:
        out += ['struct wl_client;', 'struct wl_resource;', '']
    out += [f'struct {t};'
            for t in sorted(p.types() | {i.name for i in p.ifaces})] + ['']
    for i in p.ifaces:
        up = f'{i.name}_interface'.upper()
        out += [f'#ifndef {up}', f'#define {up}',
                f'extern const struct wl_interface {i.name}_interface;',
                '#endif']
    out.append('')
    for i in p.ifaces:
        out += enums(i, is_server) + (server(i) if is_server else client(i))
    return out + ['#ifdef  __cplusplus', '}', '#endif', '', '#endif']


def main():
    args = sys.argv[1:]
    if args in (['--version'], ['-v']):
        # wayland-scanner writes this to stderr; Meson reads both
        print(f'wayland-scanner {VERSION}', file=sys.stderr)
        return
    core = False
    for opt in '--include-core-only', '-c':
        if opt in args:
            args.remove(opt)
            core = True
    if len(args) != 3:
        sys.exit('usage: wayland-scanner.py [--include-core-only] '
                 'MODE INPUT OUTPUT')
    mode, src, dst = args
    p = Protocol(src)
    if mode in ('private-code', 'public-code'):
        out = code(p, mode == 'private-code')
    elif mode in ('client-header', 'server-header'):
        out = header(p, mode == 'server-header', core)
    else:
        sys.exit(f'unknown mode {mode}')
    text = re.sub(r'\n{3,}', '\n\n', '\n'.join(out))
    with open(dst, 'w', encoding='utf-8') as f:
        f.write(f'/* Generated by wayland-scanner.py from {p.name} */\n\n'
                f'{text}\n')


if __name__ == '__main__':
    main()
