#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
test_dir=$(mktemp -d)
trap 'rm -rf "$test_dir"' EXIT
python3 - "$test_dir/hide_task_production.h" <<'PY'
from pathlib import Path
import re
import sys

source = Path('lsdriver/hide_task.h').read_text()

def line(pattern):
    match = re.search(pattern, source, re.MULTILINE)
    if not match:
        raise SystemExit(f'missing production declaration: {pattern}')
    return match.group(0)

def function(name):
    match = re.search(rf'(?m)^static\s+(?:int|bool|void)\s+{re.escape(name)}\s*\(', source)
    if not match:
        raise SystemExit(f'missing production function: {name}')
    start = match.start()
    body = source.index('{', match.end())
    end, depth = body + 1, 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]

def array(name):
    marker = f'static struct hook_entry {name}[] ='
    start = source.index(marker)
    body = source.index('{', start)
    end, depth = body + 1, 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end + (source[end] == ';')]

parts = [
    line(r'^#define HIDE_TASK_MAX_TGIDS[^\n]*'),
    line(r'^static pid_t g_hidden_tgids\[HIDE_TASK_MAX_TGIDS\];'),
    line(r'^static DEFINE_MUTEX\(g_hide_task_lock\);'),
    function('hide_task_match_tgid'),
    function('hide_task_match_pid'),
    function('pidfd_open_hook_work'),
    function('kill_hook_work'),
    array('g_hide_task_hooks'),
    function('hide_task_install'),
    function('hide_task_remove'),
]
Path(sys.argv[1]).write_text('\n\n'.join(parts) + '\n')
PY
for kernel_612 in 0 1; do
    "${CC:-cc}" -std=gnu11 -Wall -Wextra -Werror -fsanitize=address,undefined -g \
        -DFIXTURE_KERNEL_612="$kernel_612" \
        -DHIDE_TASK_PRODUCTION=\""$test_dir/hide_task_production.h"\" \
        sgame/tests/driver_hide_task_test.c -o "$test_dir/hide-task-$kernel_612"
    "$test_dir/hide-task-$kernel_612"
done
