#!/usr/bin/env python3
"""Execute emitted trampolines across every install/remove interruption point."""
import os
from pathlib import Path
import re
import struct
import subprocess
import tempfile

from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_CODE
from unicorn.arm64_const import UC_ARM64_REG_PC, UC_ARM64_REG_SP, UC_ARM64_REG_X0, UC_ARM64_REG_X29, UC_ARM64_REG_X30

ROOT = Path(__file__).resolve().parents[2]
SOURCE, TRAMPOLINE, WORK, RETURN, DYNAMIC, STACK = (0x100000, 0x200000, 0x300000, 0x400000, 0x500000, 0x600000)
NOP, PAC_A, PAC_B, AUT_A, AUT_B = 0xD503201F, 0xD503233F, 0xD503237F, 0xD50323BF, 0xD50323FF


def function(text, name):
    match = re.search(r'^.*\b' + name + r'\([^;]*?\)\s*\{', text, re.M)
    assert match, name
    end, depth = match.end(), 1
    while depth:
        depth += (text[end] == '{') - (text[end] == '}')
        end += 1
    return text[match.start():end]


def build_fixture(directory):
    text = (ROOT / 'lsdriver/inline_hook_frame.h').read_text()
    definitions = '\n'.join(re.findall(r'^#define (?:HOOK_|TRAMP_)\w+[ \t]+[^\n]*', text, re.M))
    entry = re.search(r'struct hook_entry\s*\{.*?\n\};', text, re.S)[0]
    functions = '\n'.join(function(text, name) for name in (
        'slot_alloc', 'slot_free', 'trampoline_patch', 'hook_save_orig_insts',
        'hook_patch_words', 'hook_prepare_entry', 'trampoline_build',
        'hook_entry_install', 'hook_entry_remove'))
    fixture = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include "arm64_encode/arm64_encode.h"
#define BUILD_BUG_ON(x) _Static_assert(!(x), #x)
#define READ_ONCE(x) (x)
static void test_log(const char *tag, const char *format, ...) { (void)tag; (void)format; }
#define ls_log_always_tag(...) test_log(__VA_ARGS__)
struct pt_regs { uint64_t regs[31], sp, pc, pstate, orig_x0; };
DEFINITIONS
ENTRY
static uint32_t inline_hook_trampoline_slots[TRAMP_SLOT_COUNT * TRAMP_WORDS];
static struct hook_entry *g_slot_entries[TRAMP_SLOT_COUNT];
static int trampoline_writes, entry_writes, fail_patch;
static int patch(void **addresses, uint32_t *words, int count) {
    assert(count == 1 || count == TRAMP_WORDS);
    if (fail_patch) { --fail_patch; return -EIO; }
    if (count == 1) ++entry_writes; else ++trampoline_writes;
    for (int i = 0; i < count; ++i) *(uint32_t *)addresses[i] = words[i];
    return 0;
}
static int (*fn_aarch64_insn_patch_text)(void **, uint32_t *, int) = patch;
static uint64_t generic_kallsyms_lookup_name(const char *name) { (void)name; return 0; }
static int hook_relocate_replay_insts(uint64_t source, uint64_t replay, uint32_t *words, int count) {
    (void)source; (void)replay; (void)words; (void)count; return 0;
}
FUNCTIONS
int main(int argc, char **argv) {
    assert(argc == 8);
    uint32_t original[11] = {strtoul(argv[2], NULL, 0), 0xA9BD7BFD, 0xA90157F6,
        0xA9024FF4, 0x910003FD, 0xD503201F, 0xA9424FF4, 0xA94157F6,
        0xA8C37BFD, strtoul(argv[3], NULL, 0), 0xD65F03C0};
    static uint32_t target[11]; memcpy(target, original, sizeof(target));
    struct hook_entry entry = {.target_addr = (uint64_t)target, .work_fn = (void *)0x300000,
        .slot_index = -1};
    assert(!hook_entry_install(&entry));
    unsigned index = entry.patch_index;
    assert(index < 2);
    for (size_t i = 0; i < 11; ++i) if (i != index) assert(target[i] == original[i]);
    int slot = entry.slot_index;
    uint32_t *trampoline = entry.trampoline;
    uint32_t saved[TRAMP_WORDS]; memcpy(saved, trampoline, sizeof(saved));
    hook_entry_remove(&entry);
    assert(!entry.installed && !memcmp(target, original, sizeof(target)));
    for (int i = 0; i < 1000; ++i) {
        assert(!hook_entry_install(&entry));
        hook_entry_remove(&entry);
        assert(entry.slot_index == slot && entry.trampoline == trampoline);
        assert(!memcmp(trampoline, saved, sizeof(saved)));
    }
    assert(trampoline_writes == 1 && entry_writes == 2002);
    fail_patch = 1;
    assert(hook_entry_install(&entry) == -EIO && !entry.installed);
    assert(!memcmp(target, original, sizeof(target)));
    assert(!hook_entry_install(&entry));
    fail_patch = 1;
    hook_entry_remove(&entry);
    assert(entry.installed);
    hook_entry_remove(&entry);
    assert(!entry.installed && !memcmp(target, original, sizeof(target)));
    static uint32_t second_target[11]; memcpy(second_target, original, sizeof(original));
    struct hook_entry second = {.target_addr = (uint64_t)second_target,
        .work_fn = (void *)0x300000, .slot_index = -1};
    assert(!hook_entry_install(&second) && second.slot_index != slot);
    assert(!memcmp(trampoline, saved, sizeof(saved)));
    hook_entry_remove(&second);
    entry.patch_index = 0;
    trampoline_build(saved, original, strtoull(argv[6], NULL, 0), strtoull(argv[4], NULL, 0) + 20);
    hook_prepare_entry(&entry, saved);
    uint32_t branch;
    assert(!arm64_encode_b(strtoull(argv[4], NULL, 0) + entry.patch_index * 4,
        strtoull(argv[5], NULL, 0), &branch));
    FILE *out = fopen(argv[1], "wb"); assert(out);
    fwrite(&entry.patch_index, 4, 1, out); fwrite(&branch, 4, 1, out);
    fwrite(original, sizeof(original), 1, out); fwrite(saved, sizeof(saved), 1, out);
    assert(!fclose(out));
    (void)argv[7];
}
'''
    fixture = fixture.replace('DEFINITIONS', definitions).replace('ENTRY\n', entry + '\n').replace('FUNCTIONS', functions)
    source, executable = directory / 'fixture.c', directory / 'fixture'
    source.write_text(fixture)
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-Werror', '-Wall', '-Wextra',
                    '-Wno-attributes', '-I' + str(ROOT / 'lsdriver'), str(source),
                    str(ROOT / 'lsdriver/arm64_encode/arm64_encode.c'), '-o', str(executable)], check=True)
    return executable


def xreg(index):
    return (UC_ARM64_REG_X29, UC_ARM64_REG_X30)[index - 29] if index >= 29 else UC_ARM64_REG_X0 + index


def execute(original, trampoline, patch_index, branch, installed, switch=None, mode=0, old_race=False):
    uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    for address in (SOURCE, TRAMPOLINE, WORK, RETURN, DYNAMIC):
        uc.mem_map(address, 0x1000)
    uc.mem_map(STACK, 0x20000)
    uc.mem_write(TRAMPOLINE, trampoline)
    uc.mem_write(SOURCE, original)
    if installed:
        uc.mem_write(SOURCE + patch_index * 4, struct.pack('<I', branch))
    initial = [0x1000 + i * 0x10 for i in range(31)]
    initial[30] = RETURN
    for i, value in enumerate(initial):
        uc.reg_write(xreg(i), value)
    initial_sp = STACK + 0x10000
    uc.reg_write(UC_ARM64_REG_SP, initial_sp)
    trace, signatures, switched = [], {}, False

    def hook(cpu, address, size, unused):
        nonlocal switched
        trace.append(address)
        if address in (RETURN, DYNAMIC):
            cpu.emu_stop()
            return
        if address == switch and not switched:
            switched = True
            cpu.mem_write(SOURCE + patch_index * 4,
                          original[patch_index * 4:patch_index * 4 + 4] if installed else struct.pack('<I', branch))
            cpu.ctl_remove_cache(SOURCE, SOURCE + 0x1000)
        word = struct.unpack('<I', cpu.mem_read(address, 4))[0]
        if word in (PAC_A, PAC_B):
            token = 0x5000000000000000 + len(signatures)
            signatures[token] = (cpu.reg_read(UC_ARM64_REG_X30), cpu.reg_read(UC_ARM64_REG_SP), word)
            cpu.reg_write(UC_ARM64_REG_X30, token)
            cpu.reg_write(UC_ARM64_REG_PC, address + 4)
        elif word in (AUT_A, AUT_B):
            signed = signatures.get(cpu.reg_read(UC_ARM64_REG_X30))
            expected_key = PAC_A if word == AUT_A else PAC_B
            assert signed and signed[1:] == (cpu.reg_read(UC_ARM64_REG_SP), expected_key), 'invalid PAC'
            cpu.reg_write(UC_ARM64_REG_X30, signed[0])
            cpu.reg_write(UC_ARM64_REG_PC, address + 4)
        elif address == WORK:
            # Work functions use the synthetic pt_regs; simulate their ABI clobbers.
            regs = cpu.reg_read(UC_ARM64_REG_X0)
            return_pc = cpu.reg_read(UC_ARM64_REG_X30)
            if mode == 2:
                cpu.mem_write(regs + 256, struct.pack('<Q', DYNAMIC))
            for i in range(19):
                cpu.reg_write(xreg(i), 0x9000 + i)
            cpu.reg_write(UC_ARM64_REG_X0, 1 if mode == 1 else 0)
            cpu.reg_write(UC_ARM64_REG_PC, return_pc)

    uc.hook_add(UC_HOOK_CODE, hook)
    if old_race:
        # Old removal: CPU has passed the patched BTI, with an unsigned LR.
        uc.emu_start(SOURCE + 4, RETURN, count=1000)
    else:
        uc.emu_start(SOURCE, 0, count=1000)
    expected_pc = DYNAMIC if mode == 2 and WORK in trace else RETURN
    assert uc.reg_read(UC_ARM64_REG_PC) == expected_pc
    assert uc.reg_read(UC_ARM64_REG_SP) == initial_sp
    for i in list(range(16)) + list(range(18, 31)):
        assert uc.reg_read(xreg(i)) == initial[i], (i, hex(uc.reg_read(xreg(i))), hex(initial[i]))
    return trace


def main():
    cases = 0
    with tempfile.TemporaryDirectory(prefix='driver-hook-test-') as temp:
        directory = Path(temp)
        executable = build_fixture(directory)
        for first, last in ((PAC_A, AUT_A), (PAC_B, AUT_B),
                            (0xD503245F, NOP), (0xD503249F, NOP), (0xD50324DF, NOP), (NOP, NOP)):
            output = directory / 'code.bin'
            subprocess.run([str(executable), str(output), hex(first), hex(last),
                            hex(SOURCE), hex(TRAMPOLINE), hex(WORK), '0'], check=True)
            data = output.read_bytes()
            patch_index, branch = struct.unpack('<II', data[:8])
            original, trampoline = data[8:52], data[52:]
            for installed in (False, True):
                for mode in range(3):
                    trace = execute(original, trampoline, patch_index, branch, installed, mode=mode)
                    for pc in dict.fromkeys(trace[:-1]):
                        execute(original, trampoline, patch_index, branch, installed, switch=pc, mode=mode)
                        cases += 1
            if first == PAC_A:
                try:
                    execute(original, trampoline, patch_index, branch, False, old_race=True)
                except AssertionError as error:
                    assert str(error) == 'invalid PAC'
                else:
                    raise AssertionError('old five-word removal did not reproduce FPAC')
    print(f'PASS: old FPAC reproduced; {cases} instruction-boundary install/remove cases; '
          'PAC A/B, BTI, passthrough/skip/dynamic PC; stable trampolines and failed patch cleanup')


if __name__ == '__main__':
    main()
