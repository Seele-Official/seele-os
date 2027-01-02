import assert from 'node:assert/strict';
import { mkdirSync, mkdtempSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { describe, it } from 'node:test';

import { createScratchDisk } from '../lib/disk.ts';
import { checkDiskCache, writeDiskStamp } from '../lib/disk_cache.ts';
import { buildImageFromManifest } from '../lib/mkfs.ts';
import type { BuildPaths } from '../lib/paths.ts';
import { buildTestBootargs, qemuArgs } from '../lib/qemu.ts';
import { DEFAULT_MAX_BUFFER_BYTES, TestOutputFilter } from '../lib/test_output.ts';

function makeTempDir(): { readonly path: string } & Disposable {
    const path = mkdtempSync(join(tmpdir(), 'seele-qemu-cli-test-'));
    return { path, [Symbol.dispose]: () => rmSync(path, { recursive: true, force: true }) };
}

function fakeBuildPaths(): BuildPaths {
    return {
        buildDir: '/tmp/seele-build',
        kernelElf: '/tmp/seele-build/kernel.elf',
        diskImage: '/tmp/seele-build/disk.img',
        scratchDiskImage: '/tmp/seele-build/scratch.img',
    };
}

describe('qemuArgs', () => {
    it('omits snapshot=on and scratch disk in interactive mode', () => {
        const paths = fakeBuildPaths();
        const args = qemuArgs({
            harts: 2,
            paths,
            append: '',
            attachScratchDisk: false,
            snapshot: false,
        });

        assert.ok(args.includes(`file=${paths.diskImage},if=none,format=raw,id=x0`));
        assert.equal(
            args.some((arg) => arg.includes('snapshot=on')),
            false,
        );
        assert.equal(
            args.some((arg) => arg.includes('id=x1')),
            false,
        );
        assert.equal(args.includes('-append'), false);
    });

    it('appends snapshot=on to both primary and scratch drives when snapshot is true', () => {
        const paths = fakeBuildPaths();
        const args = qemuArgs({
            harts: 4,
            paths,
            append: 'test=all',
            attachScratchDisk: true,
            snapshot: true,
        });

        assert.ok(args.includes(`file=${paths.diskImage},if=none,format=raw,id=x0,snapshot=on`));
        assert.ok(
            args.includes(`file=${paths.scratchDiskImage},if=none,format=raw,id=x1,snapshot=on`),
        );
        const appendIdx = args.indexOf('-append');
        assert.notEqual(appendIdx, -1);
        assert.equal(args[appendIdx + 1], 'test=all');
    });

    it('appends snapshot=on only to primary drive when scratch disk is disabled', () => {
        const paths = fakeBuildPaths();
        const args = qemuArgs({
            harts: 1,
            paths,
            append: '',
            attachScratchDisk: false,
            snapshot: true,
        });

        assert.ok(args.includes(`file=${paths.diskImage},if=none,format=raw,id=x0,snapshot=on`));
        assert.equal(
            args.some((arg) => arg.includes('id=x1')),
            false,
        );
    });

    it('attaches scratch disk without snapshot=on when snapshot is false', () => {
        const paths = fakeBuildPaths();
        const args = qemuArgs({
            harts: 2,
            paths,
            append: '',
            attachScratchDisk: true,
            snapshot: false,
        });

        assert.ok(args.includes(`file=${paths.diskImage},if=none,format=raw,id=x0`));
        assert.ok(args.includes(`file=${paths.scratchDiskImage},if=none,format=raw,id=x1`));
        assert.equal(
            args.some((arg) => arg.includes('snapshot=on')),
            false,
        );
    });
});

describe('buildTestBootargs', () => {
    it('builds default filter bootargs without optional flags', () => {
        assert.equal(
            buildTestBootargs({ filter: 'all', list: false, verbose: false, failFast: false }),
            'test=all',
        );
    });

    it('includes complex filter expressions and individual flags', () => {
        assert.equal(
            buildTestBootargs({
                filter: 'mm.*,buddy.*,-*death*',
                list: false,
                verbose: true,
                failFast: false,
            }),
            'test=mm.*,buddy.*,-*death* test_verbose=1',
        );

        assert.equal(
            buildTestBootargs({
                filter: '@smp',
                list: true,
                verbose: false,
                failFast: false,
            }),
            'test=@smp test_list=1',
        );

        assert.equal(
            buildTestBootargs({
                filter: 'sched.*',
                list: false,
                verbose: false,
                failFast: true,
            }),
            'test=sched.* test_fail_fast=1',
        );
    });

    it('combines all flags in deterministic order', () => {
        assert.equal(
            buildTestBootargs({
                filter: 'mm.*',
                list: true,
                verbose: true,
                failFast: true,
            }),
            'test=mm.* test_list=1 test_verbose=1 test_fail_fast=1',
        );
    });
});

describe('TestOutputFilter', () => {
    it('suppresses pre-[ktest] OpenSBI output in quiet mode and streams ktest lines', () => {
        const emitted: string[] = [];
        let activityCount = 0;
        const filter = new TestOutputFilter({
            verbose: false,
            maxBufferBytes: DEFAULT_MAX_BUFFER_BYTES,
            onEmit: (text) => emitted.push(text),
            onActivity: () => {
                activityCount += 1;
            },
        });

        filter.push('OpenSBI v1.6\r\nPlatform Name : riscv-virtio,qemu\r\n');
        assert.equal(filter.ktestSeen, false);
        assert.equal(emitted.length, 0);
        assert.equal(filter.describeProgress(), 'before [ktest] output started');

        // Split the [ktest] marker across chunks to verify line framing.
        filter.push('[kt');
        assert.equal(filter.ktestSeen, false);
        filter.push('est] running 2 cases\r\n[ RUN  ] mm.buddy_alloc\r\n');

        assert.equal(filter.ktestSeen, true);
        assert.equal(filter.lastRunningCase, 'mm.buddy_alloc');
        assert.equal(filter.activeCase, 'mm.buddy_alloc');
        assert.equal(filter.describeProgress(), 'active case: mm.buddy_alloc');

        filter.push(
            '[ PASS ] mm.buddy_alloc (4 ms)\r\n[ RUN  ] sched.smp_barrier\r\n[ FAIL ] sched.smp_barrier (12 ms)\r\n[ktest] summary: 1 passed, 1 failed\r\n',
        );
        filter.flush();

        assert.equal(filter.lastRunningCase, 'sched.smp_barrier');
        assert.equal(filter.activeCase, undefined);
        assert.equal(filter.describeProgress(), 'last running case: sched.smp_barrier');
        assert.ok(activityCount >= 3);
        assert.equal(
            emitted.join(''),
            [
                '[ktest] running 2 cases',
                '[ RUN  ] mm.buddy_alloc',
                '[ PASS ] mm.buddy_alloc (4 ms)',
                '[ RUN  ] sched.smp_barrier',
                '[ FAIL ] sched.smp_barrier (12 ms)',
                '[ktest] summary: 1 passed, 1 failed',
                '',
            ].join('\n'),
        );

        // Pre-ktest output is NOT dumped once [ktest] was reached.
        const dumped: string[] = [];
        assert.equal(
            filter.dumpPreKtestBuffer((text) => dumped.push(text)),
            false,
        );
        assert.deepEqual(dumped, []);
    });

    it('dumps buffered boot output on early crash before [ktest] is reached', () => {
        const emitted: string[] = [];
        const filter = new TestOutputFilter({
            verbose: false,
            maxBufferBytes: DEFAULT_MAX_BUFFER_BYTES,
            onEmit: (text) => emitted.push(text),
            onActivity: () => {},
        });

        filter.push('OpenSBI v1.6\r\n[PANIC] early boot page fault at 0x0');
        assert.equal(emitted.length, 0);
        assert.equal(filter.ktestSeen, false);

        const dumped: string[] = [];
        const wrote = filter.dumpPreKtestBuffer((text) => dumped.push(text));
        assert.equal(wrote, true);
        assert.equal(dumped.join(''), 'OpenSBI v1.6\n[PANIC] early boot page fault at 0x0');
    });

    it('evicts oldest buffered lines when exceeding maxBufferBytes', () => {
        const filter = new TestOutputFilter({
            verbose: false,
            maxBufferBytes: 32,
            onEmit: () => {},
            onActivity: () => {},
        });

        filter.push('line-0000000001\nline-0000000002\nline-0000000003\n');
        assert.equal(filter.bufferTruncated, true);

        const dumped: string[] = [];
        assert.equal(
            filter.dumpPreKtestBuffer((text) => dumped.push(text)),
            true,
        );
        const text = dumped.join('');
        assert.ok(text.includes('truncated to buffer limit'));
        assert.equal(text.includes('line-0000000001'), false);
        assert.ok(text.includes('line-0000000003'));
    });

    it('passes all output through unfiltered in verbose mode while tracking active case', () => {
        const emitted: string[] = [];
        const filter = new TestOutputFilter({
            verbose: true,
            maxBufferBytes: DEFAULT_MAX_BUFFER_BYTES,
            onEmit: (text) => emitted.push(text),
            onActivity: () => {},
        });

        filter.push(
            'OpenSBI v1.6\r\n[DEBUG] init\r\n[ktest] running 1 case\r\n[ RUN  ] fs.fat\r\n',
        );
        filter.flush();

        assert.equal(filter.ktestSeen, true);
        assert.equal(filter.lastRunningCase, 'fs.fat');
        assert.equal(filter.activeCase, 'fs.fat');
        assert.equal(
            emitted.join(''),
            'OpenSBI v1.6\r\n[DEBUG] init\r\n[ktest] running 1 case\r\n[ RUN  ] fs.fat\r\n',
        );

        const dumped: string[] = [];
        assert.equal(
            filter.dumpPreKtestBuffer((text) => dumped.push(text)),
            false,
        );
        assert.deepEqual(dumped, []);
    });

    it('parses per-case timeout_ms overrides and invokes case lifecycle callbacks', () => {
        const starts: Array<{ readonly name: string; readonly timeoutMs: number | undefined }> = [];
        const ends: string[] = [];
        const filter = new TestOutputFilter({
            verbose: false,
            maxBufferBytes: DEFAULT_MAX_BUFFER_BYTES,
            onEmit: () => {},
            onActivity: () => {},
            onCaseStart: (name, timeoutMs) => starts.push({ name, timeoutMs }),
            onCaseEnd: (name) => ends.push(name),
        });

        filter.push('[ktest] running 3 cases\r\n');
        assert.equal(filter.activeCaseTimeoutMs, undefined);

        filter.push('[ RUN  ] suite.case (timeout=30000 ms)\r\n');
        assert.equal(filter.activeCase, 'suite.case');
        assert.equal(filter.activeCaseTimeoutMs, 30000);
        assert.deepEqual(starts, [{ name: 'suite.case', timeoutMs: 30000 }]);

        filter.push('[ PASS ] suite.case (1200 ms)\r\n');
        assert.equal(filter.activeCase, undefined);
        assert.equal(filter.activeCaseTimeoutMs, undefined);
        assert.deepEqual(ends, ['suite.case']);

        filter.push('[ RUN  ] suite.default_timeout\r\n');
        assert.equal(filter.activeCase, 'suite.default_timeout');
        assert.equal(filter.activeCaseTimeoutMs, undefined);
        filter.push('[ FAIL ] suite.default_timeout (5 ms)\r\n');
        assert.equal(filter.activeCase, undefined);
        assert.equal(filter.activeCaseTimeoutMs, undefined);

        filter.push('[ RUN  ] suite.skipped (timeout=45000 ms)\r\n');
        assert.equal(filter.activeCaseTimeoutMs, 45000);
        filter.push('[ SKIP ] suite.skipped\r\n');
        assert.equal(filter.activeCase, undefined);
        assert.equal(filter.activeCaseTimeoutMs, undefined);

        assert.deepEqual(starts, [
            { name: 'suite.case', timeoutMs: 30000 },
            { name: 'suite.default_timeout', timeoutMs: undefined },
            { name: 'suite.skipped', timeoutMs: 45000 },
        ]);
        assert.deepEqual(ends, ['suite.case', 'suite.default_timeout', 'suite.skipped']);
    });
});

describe('disk cache stamp', () => {
    it('skips rebuild when images and inputs match, and invalidates on missing or changed files', async () => {
        using dir = makeTempDir();
        const binFile = join(dir.path, 'init.elf');
        const extraDir = join(dir.path, 'extra');
        mkdirSync(extraDir, { recursive: true });
        writeFileSync(binFile, 'ELF-V1');
        writeFileSync(join(extraDir, 'data.txt'), 'v1');

        const configPath = join(dir.path, 'disk.json');
        const diskImage = join(dir.path, 'disk.img');
        const scratchDiskImage = join(dir.path, 'scratch.img');
        const stampPath = join(dir.path, '.disk.stamp');

        writeFileSync(
            configPath,
            JSON.stringify({
                size: '2MiB',
                fs: 'fat',
                label: 'CACHE_TEST',
                tree: {
                    sbin: { init: { $src: '${binFile}', $mode: '0755' } },
                    extra: { $hostDir: extraDir },
                },
            }),
        );

        const cacheOpts = {
            configPath,
            vars: { binFile },
            repoRoot: dir.path,
            diskImage,
            scratchDiskImage,
            stampPath,
        };

        // Initially missing disk images and stamp -> stale.
        const initial = checkDiskCache(cacheOpts);
        assert.equal(initial.upToDate, false);

        await buildImageFromManifest({
            configPath,
            outputPath: diskImage,
            vars: { binFile },
            repoRoot: dir.path,
        });
        await createScratchDisk(scratchDiskImage);
        await writeDiskStamp(stampPath, initial.stamp);

        // Unchanged inputs -> up to date.
        const second = checkDiskCache(cacheOpts);
        assert.equal(second.upToDate, true);
        assert.equal(second.stamp, initial.stamp);

        // Modifying a $src input invalidates the stamp (even with same byte length).
        writeFileSync(binFile, 'ELF-V2');
        const afterSrcChange = checkDiskCache(cacheOpts);
        assert.equal(afterSrcChange.upToDate, false);
        assert.notEqual(afterSrcChange.stamp, initial.stamp);
        await writeDiskStamp(stampPath, afterSrcChange.stamp);
        assert.equal(checkDiskCache(cacheOpts).upToDate, true);

        // Modifying a file inside $hostDir invalidates the stamp.
        writeFileSync(join(extraDir, 'data.txt'), 'v2');
        const afterDirChange = checkDiskCache(cacheOpts);
        assert.equal(afterDirChange.upToDate, false);
        await writeDiskStamp(stampPath, afterDirChange.stamp);
        assert.equal(checkDiskCache(cacheOpts).upToDate, true);

        // Removing scratch.img invalidates cache even when stamp matches.
        rmSync(scratchDiskImage);
        assert.equal(checkDiskCache(cacheOpts).upToDate, false);
    });

    it('invalidates the cache stamp when an extraInputs file changes or appears', async () => {
        using dir = makeTempDir();
        const binFile = join(dir.path, 'init.elf');
        const toolFile = join(dir.path, 'mkfs_tool.ts');
        const missingAddon = join(dir.path, 'seele_fs_napi.node');
        writeFileSync(binFile, 'ELF-V1');
        writeFileSync(toolFile, 'export const v = 1;');

        const configPath = join(dir.path, 'disk.json');
        const diskImage = join(dir.path, 'disk.img');
        const scratchDiskImage = join(dir.path, 'scratch.img');
        const stampPath = join(dir.path, '.disk.stamp');

        writeFileSync(
            configPath,
            JSON.stringify({
                size: '2MiB',
                fs: 'fat',
                label: 'EXTRA_TEST',
                tree: {
                    sbin: { init: { $src: '${binFile}', $mode: '0755' } },
                },
            }),
        );

        const cacheOpts = {
            configPath,
            vars: { binFile },
            repoRoot: dir.path,
            diskImage,
            scratchDiskImage,
            stampPath,
            extraInputs: [toolFile, missingAddon],
        };

        const initial = checkDiskCache(cacheOpts);
        assert.equal(initial.upToDate, false);

        await buildImageFromManifest({
            configPath,
            outputPath: diskImage,
            vars: { binFile },
            repoRoot: dir.path,
        });
        await createScratchDisk(scratchDiskImage);
        await writeDiskStamp(stampPath, initial.stamp);
        assert.equal(checkDiskCache(cacheOpts).upToDate, true);

        // Changing a file listed in extraInputs invalidates the cache.
        writeFileSync(toolFile, 'export const v = 2;');
        const afterToolChange = checkDiskCache(cacheOpts);
        assert.equal(afterToolChange.upToDate, false);
        assert.notEqual(afterToolChange.stamp, initial.stamp);
        await writeDiskStamp(stampPath, afterToolChange.stamp);
        assert.equal(checkDiskCache(cacheOpts).upToDate, true);

        // Creating a previously missing extraInputs file also invalidates the cache.
        writeFileSync(missingAddon, 'addon-binary');
        const afterAddonAppear = checkDiskCache(cacheOpts);
        assert.equal(afterAddonAppear.upToDate, false);
        assert.notEqual(afterAddonAppear.stamp, afterToolChange.stamp);
    });
});
