#!/usr/bin/env python3
# Generates src/host64/steam_ifaces.h (vtable layouts for src/host64/steam.c)
# from the Steamworks SDK 1.37 headers, e.g. the v1.37 commit of
# github.com/rlabrecque/SteamworksSDK:
#   python3 tools/gen_steam_ifaces.py <sdk>/public/steam src/host64/steam_ifaces.h
import re, sys, glob, os
sdk = sys.argv[1]
out = sys.argv[2]
classes = {}
order = []
for path in sorted(glob.glob(os.path.join(sdk, 'isteam*.h'))):
    src = open(path, encoding='latin-1').read()
    # Mac build: drop #if _PS3 / _SERVER blocks (keep their #else part)
    lines, stack = [], []
    for ln in src.split('\n'):
        t = ln.strip()
        if t.startswith('#if'):
            stack.append([('_PS3' in t or '_SERVER' in t), ('_PS3' in t or '_SERVER' in t)])
            continue
        if t.startswith('#else') and stack:
            if stack[-1][0]: stack[-1][1] = not stack[-1][1]
            # only flip blocks we care about
            continue
        if t.startswith('#endif') and stack:
            stack.pop(); continue
        if t.startswith('#'):
            continue
        if any(e[1] for e in stack):
            continue
        lines.append(ln)
    src = '\n'.join(lines)
    src = re.sub(r'/\*.*?\*/', '', src, flags=re.S)
    src = re.sub(r'//[^\n]*', '', src)
    for m in re.finditer(r'\bclass\s+(ISteam\w+)\s*(?::[^{;]*)?\{', src):
        name = m.group(1)
        i = m.end(); depth = 1
        while depth:
            c = src[i]
            depth += (c == '{') - (c == '}')
            i += 1
        body = src[m.end():i - 1]
        meths = []
        for v in re.finditer(r'\bvirtual\s+([^;{]*?)\b(\w+)\s*\(', body):
            ret = ' '.join(v.group(1).split())
            if v.group(2) == name:  # virtual destructor: two Itanium vtable slots
                meths += [('~' + name + '_D1', 'void'), ('~' + name + '_D0', 'void')]
                continue
            meths.append((v.group(2), ret))
        if meths and name not in classes:
            classes[name] = meths
            order.append(name)
keep = ['ISteamClient','ISteamUser','ISteamFriends','ISteamUtils','ISteamMatchmaking','ISteamMatchmakingServers',
        'ISteamUserStats','ISteamApps','ISteamNetworking','ISteamRemoteStorage','ISteamScreenshots','ISteamHTTP',
        'ISteamUnifiedMessages','ISteamController','ISteamUGC','ISteamAppList','ISteamMusic','ISteamMusicRemote',
        'ISteamHTMLSurface','ISteamInventory','ISteamVideo','ISteamGameServer','ISteamGameServerStats']
order = [c for c in order if c in keep]
with open(out, 'w') as f:
    f.write('// Generated from the Steamworks SDK 1.37 headers (public/steam/isteam*.h,\n'
            '// virtual methods in declaration order incl. STEAM_PRIVATE_API ones); the vtable\n'
            '// layout of the interface versions Mankind Divided requests. Do not edit.\n#pragma once\n\n')
    for c in order:
        f.write('static const struct smethod m_%s[] = {\n' % c)
        for n, r in classes[c]:
            kind = 'R_STR' if re.search(r'const\s+char\s*\*$', r) else ('R_VOID' if r == 'void' else ('R_FLOAT' if r in ('float','double') else 'R_INT'))
            f.write('    {"%s", %s},\n' % (n, kind))
        f.write('};\n')
    f.write('\n#define STEAM_CLASSES(X) \\\n')
    for c in order:
        f.write('    X(%s) \\\n' % c)
    f.write('\n')
for c in order: print(c, len(classes[c]))
