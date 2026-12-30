import assert from 'node:assert/strict';
import { describe, it } from 'node:test';

import { DEFAULT_FILE_MODE, interpolateJsonVars, parseManifest } from '../lib/manifest.ts';

describe('manifest', () => {
    it('interpolates nested template variables without touching keys', () => {
        assert.deepEqual(
            interpolateJsonVars(
                { $src: '${buildDir}/user/${name}.elf', list: ['${root}/a', 42, null] },
                { buildDir: 'build-test', name: 'shell', root: '/repo' },
            ),
            { $src: 'build-test/user/shell.elf', list: ['/repo/a', 42, null] },
        );
        assert.throws(() => interpolateJsonVars('${unclosed', {}), /malformed\/unclosed/);
        assert.throws(() => interpolateJsonVars('${missing}', {}), /unresolved template variable/);
    });

    it('parses raw and GPT manifests with defaults, aliases, and units', () => {
        const raw = parseManifest(
            {
                size: '2MiB',
                fs: 'fat',
                label: 'TEST_RAW',
                tree: {
                    bin: { app: { $src: '${buildDir}/app.elf', $mode: '0755' } },
                    hello: { $content: 'hi\n', $mode: 0o644 },
                    etc: { $hostDir: 'tools' },
                    empty: {},
                },
            },
            { buildDir: 'build' },
        );
        assert.equal(raw.table, 'raw');
        assert.equal(raw.size, 2 * 1024 * 1024);
        assert.deepEqual(raw.tree, {
            bin: {
                kind: 'dir',
                entries: { app: { kind: 'src', src: 'build/app.elf', mode: 0o755 } },
            },
            hello: { kind: 'content', content: 'hi\n', mode: 0o644 },
            etc: { kind: 'hostDir', hostDir: 'tools', mode: DEFAULT_FILE_MODE },
            empty: { kind: 'dir', entries: {} },
        });

        const minimal = parseManifest({ size: '2MiB', fs: 'fat' }, {});
        assert.equal(minimal.table, 'raw');
        assert.equal(minimal.label, '');
        assert.deepEqual(minimal.tree, {});

        const gpt = parseManifest(
            {
                size: '64MiB',
                table: 'gpt',
                diskGuid: '12345678-1234-4234-8234-1234567890ab',
                partitions: [
                    { name: 'esp', type: 'esp', size: '16MiB', fs: 'fat' },
                    { name: 'rootfs', type: 'riscv64-root', size: 'remaining', fs: 'fat32' },
                ],
            },
            {},
        );
        assert.equal(gpt.table, 'gpt');
        assert.equal(gpt.diskGuid, '12345678-1234-4234-8234-1234567890AB');
        assert.equal(gpt.partitions[0]?.type, 'C12A7328-F81F-11D2-BA4B-00A0C93EC93B');
        assert.equal(gpt.partitions[1]?.type, '72EC70A6-CF74-40E6-BD49-4BDA08E8F224');
    });

    it('rejects invalid manifests', () => {
        const badCases: readonly unknown[] = [
            {
                size: '64MiB',
                table: 'gpt',
                partitions: [
                    { name: 'a', type: 'esp', size: 'remaining', fs: 'fat' },
                    { name: 'b', type: 'riscv64-root', size: '16MiB', fs: 'fat' },
                ],
            },
            {
                size: '64MiB',
                table: 'gpt',
                partitions: [{ name: '分区', type: 'esp', size: 'remaining', fs: 'fat' }],
            },
            {
                size: '64MiB',
                table: 'gpt',
                partitions: [{ name: 'a'.repeat(37), type: 'esp', size: 'remaining', fs: 'fat' }],
            },
            { size: 513, fs: 'fat' },
            { size: '2MiB', fs: 'fat', tree: { $bad: { $content: 'nope' } } },
            { size: '2MiB', fs: 'fat', extra: true },
        ];
        for (const input of badCases) {
            assert.throws(() => parseManifest(input, {}));
        }
    });
});
