import assert from 'node:assert/strict';
import {
    mkdirSync,
    mkdtempSync,
    readdirSync,
    readFileSync,
    rmSync,
    statSync,
    writeFileSync,
} from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { describe, it } from 'node:test';

import GPT from 'gpt';

import { loadFsAddon } from '../lib/fs_addon.ts';
import { FIRST_USABLE_LBA } from '../lib/gpt.ts';
import { writeSparseImageAtomic } from '../lib/image.ts';
import { SECTOR_SIZE } from '../lib/manifest.ts';
import { buildImageFromManifest } from '../lib/mkfs.ts';

function makeTempDir(): { readonly path: string } & Disposable {
    const path = mkdtempSync(join(tmpdir(), 'seele-tools-test-'));
    return { path, [Symbol.dispose]: () => rmSync(path, { recursive: true, force: true }) };
}

describe('mkfs & sparse image', () => {
    const addon = loadFsAddon();

    it('writes sparse images atomically without leaving temp files', async () => {
        using dir = makeTempDir();
        const totalSize = 8 * 1024 * 1024;
        const buf = Buffer.alloc(totalSize);
        Buffer.from('START').copy(buf, 0);
        Buffer.from('END').copy(buf, totalSize - 3);

        const outPath = join(dir.path, 'sparse.img');
        await writeSparseImageAtomic(outPath, buf);

        assert.deepEqual(readdirSync(dir.path), ['sparse.img']);
        const st = statSync(outPath);
        assert.equal(st.size, totalSize);
        if (process.platform === 'linux') {
            assert.ok(st.blocks * 512 < st.size);
        }
        assert.equal(readFileSync(outPath).equals(buf), true);
    });

    it('builds a raw FAT image with $src, $content, $hostDir, and empty dirs', async () => {
        using dir = makeTempDir();
        const srcFile = join(dir.path, 'hello.txt');
        writeFileSync(srcFile, 'from-src\n');
        const assets = join(dir.path, 'assets');
        mkdirSync(join(assets, 'nested'), { recursive: true });
        writeFileSync(join(assets, 'top.txt'), 'top');
        writeFileSync(join(assets, 'nested', 'deep.txt'), 'deep');

        const configPath = join(dir.path, 'raw.json');
        const outputPath = join(dir.path, 'raw.img');
        writeFileSync(
            configPath,
            JSON.stringify({
                size: '2MiB',
                fs: 'fat',
                label: 'RAW_TEST',
                tree: {
                    bin: { hello: { $src: '${srcFile}', $mode: '0755' } },
                    note: { $content: 'inline\n' },
                    assets: { $hostDir: assets },
                    empty: {},
                },
            }),
        );

        const result = await buildImageFromManifest({
            configPath,
            outputPath,
            vars: { srcFile },
            repoRoot: dir.path,
        });
        assert.equal(result.table, 'raw');
        assert.equal(result.partitions[0]?.dirCount, 4);
        assert.equal(result.partitions[0]?.fileCount, 4);

        using vol = addon.mountVolume(readFileSync(outputPath), 'fat');
        assert.equal(vol.readFile('/bin/hello').toString('utf8'), 'from-src\n');
        assert.equal(vol.readFile('/note').toString('utf8'), 'inline\n');
        assert.equal(vol.readFile('/assets/top.txt').toString('utf8'), 'top');
        assert.equal(vol.readFile('/assets/nested/deep.txt').toString('utf8'), 'deep');
        assert.equal(vol.stat('/empty').isDir, true);
    });

    it('builds a GPT image with ESP + FAT32 rootfs readable via GPT.parse and mountVolume', async () => {
        using dir = makeTempDir();
        const binFile = join(dir.path, 'demo.elf');
        writeFileSync(binFile, 'FAKE-ELF-BYTES');

        const configPath = join(dir.path, 'gpt.json');
        const outputPath = join(dir.path, 'disk.img');
        writeFileSync(
            configPath,
            JSON.stringify({
                size: '64MiB',
                table: 'gpt',
                partitions: [
                    {
                        name: 'esp',
                        type: 'esp',
                        size: '16MiB',
                        fs: 'fat',
                        label: 'EFI',
                        tree: { EFI: { BOOT: { 'readme.txt': { $content: 'esp-ok' } } } },
                    },
                    {
                        name: 'rootfs',
                        type: 'riscv64-root',
                        size: 'remaining',
                        fs: 'fat32',
                        label: 'SEELE_ROOT',
                        tree: { bin: { demo: { $src: binFile, $mode: '0755' } }, dev: {}, tmp: {} },
                    },
                ],
            }),
        );

        const result = await buildImageFromManifest({ configPath, outputPath, repoRoot: dir.path });
        assert.equal(result.table, 'gpt');
        assert.equal(result.partitions.length, 2);

        const diskBuf = readFileSync(outputPath);
        const gpt = GPT.parse(diskBuf.subarray(SECTOR_SIZE, FIRST_USABLE_LBA * SECTOR_SIZE), 0);
        assert.equal(gpt.verify(), true);
        const [espPart, rootPart] = gpt.partitions;
        assert.ok(espPart !== undefined && rootPart !== undefined);

        const sliceOf = (p: typeof espPart) =>
            diskBuf.subarray(
                Number(p.firstLBA) * SECTOR_SIZE,
                (Number(p.lastLBA) + 1) * SECTOR_SIZE,
            );

        using espVol = addon.mountVolume(sliceOf(espPart), 'fat');
        assert.equal(espVol.readFile('/EFI/BOOT/readme.txt').toString('utf8'), 'esp-ok');

        using rootVol = addon.mountVolume(sliceOf(rootPart), 'fat32');
        assert.equal(rootVol.readFile('/bin/demo').toString('utf8'), 'FAKE-ELF-BYTES');
        assert.equal(rootVol.stat('/dev').isDir, true);
        assert.equal(rootVol.stat('/tmp').isDir, true);
    });
});
