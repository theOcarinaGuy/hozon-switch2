#!/usr/bin/env bash
# FTP server checks: builds switch/source/ftp.c for the host and drives it with
# Python's ftplib, including the ls-style options GUI clients send (GNOME Files: "LIST -a").
set -euo pipefail
cd "$(dirname "$0")/.."
T=$(mktemp -d)
trap 'kill $SRV 2>/dev/null || true; [ -s "$T/server.log" ] && sed "s/^/    server: /" "$T/server.log"; rm -rf "$T"' EXIT
cc -std=gnu11 -Wall -Wno-format-truncation -O1 -fsanitize=address,undefined -pthread \
   -o "$T/ftp_main" tests/ftp_main.c switch/source/ftp.c
mkdir -p "$T/root/sdmc:/switch/hozon" "$T/root/sdmc:/kaihen"
echo hi >"$T/root/sdmc:/switch/hozon/hozon.ini"
PORT=18766
(cd "$T/root" && exec "$T/ftp_main" $PORT secret) 2>"$T/server.log" &
SRV=$!
for _ in $(seq 50); do python3 -c "import socket;socket.create_connection(('127.0.0.1',$PORT),1)" 2>/dev/null && break; sleep 0.1; done
PORT=$PORT python3 - <<'PY'
import ftplib, os
f = ftplib.FTP(); f.connect('127.0.0.1', int(os.environ['PORT']), timeout=5)
f.login('hozon', 'secret')
ok = fail = 0
def check(name, cond):
    global ok, fail
    print(('  PASS ' if cond else '  FAIL ') + name)
    if cond: ok += 1
    else: fail += 1
def ls(cmd):
    out = []
    try:
        f.retrlines(cmd, out.append)
    except ftplib.Error as e:
        return f'<{e}>'
    return ' '.join(out)
check('LIST lists the root',            'switch' in ls('LIST') and 'kaihen' in ls('LIST'))
check('LIST -a lists the root (gvfs)',   'switch' in ls('LIST -a'))
check('LIST -la lists the root',         'kaihen' in ls('LIST -la'))
check('LIST -a -l /switch',              'hozon' in ls('LIST -a -l /switch'))
check('LIST -a switch (relative)',       'hozon' in ls('LIST -a switch'))
check('NLST -a /switch/hozon',           'hozon.ini' in ls('NLST -a /switch/hozon'))
f.cwd('/switch')
check('LIST -a after CWD lists the cwd', 'hozon' in ls('LIST -a'))
check('LIST hozon (no options)',         'hozon.ini' in ls('LIST hozon'))
f.quit()
print(f'{ok} passed, {fail} failed')
raise SystemExit(1 if fail else 0)
PY
