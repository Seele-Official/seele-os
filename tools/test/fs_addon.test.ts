import assert from 'node:assert/strict';
import { describe, it } from 'node:test';

import { loadFsAddon, type FsVolume } from '../lib/fs_addon.ts';

const addon = loadFsAddon();

describe('seele_fs_napi', () => {
    it('formats fat/fat16/fat32 and validates arguments via reflection', () => {
        const small = Buffer.alloc(2 * 1024 * 1024);
        addon.formatVolume(small, 'fat', 'SMALL_FAT');
        addon.formatVolume(small, 'fat16', 'FAT16_VOL');
        assert.throws(() => addon.formatVolume(Buffer.alloc(16 * 1024 * 1024), 'fat32'));
        addon.formatVolume(Buffer.alloc(40 * 1024 * 1024), 'fat32', 'FAT32_VOL');

        assert.throws(() => Reflect.apply(addon.formatVolume, undefined, []), TypeError);
        assert.throws(
            () => Reflect.apply(addon.formatVolume, undefined, [small, 'fat', 'LBL', 'extra']),
            /formatVolume: expected at most 3 args, got 4/,
        );
        assert.throws(() => addon.formatVolume(Buffer.alloc(513), 'fat'), RangeError);
        assert.throws(() => addon.formatVolume(small, 'ext4'), TypeError);
        assert.throws(() => addon.formatVolume(small, 'fat', 'TOO_LONG_LABEL'), RangeError);

        const ab = new ArrayBuffer(2 * 1024 * 1024);
        const view = new Uint8Array(ab);
        ab.transfer();
        assert.throws(() => addon.formatVolume(view, 'fat'), {
            name: 'TypeError',
            message: /backing ArrayBuffer is detached/,
        });
    });

    it('supports volume CRUD, persistence across remount, and concurrent mounts', () => {
        const buf = Buffer.alloc(4 * 1024 * 1024);
        addon.formatVolume(buf, 'fat', 'TEST_FS');

        {
            using vol = addon.mountVolume(buf, 'fat');
            vol.mkdir('/bin', 0o755);
            vol.mkdir('/empty');

            const initial = Buffer.from('hello world, initial content');
            vol.writeFile('/bin/tool', initial, 0o755);
            assert.deepEqual(vol.readFile('/bin/tool'), initial);

            // Overwrite with shorter content truncates cleanly; empty files work.
            vol.writeFile('/bin/tool', Buffer.from('v2'), 0o755);
            assert.deepEqual(vol.readFile('/bin/tool'), Buffer.from('v2'));
            vol.writeFile('/bin/zero', Buffer.alloc(0));
            assert.equal(vol.readFile('/bin/zero').length, 0);

            const st = vol.stat('/bin/tool');
            assert.equal(st.name, 'tool');
            assert.equal(st.isDir, false);
            assert.equal(st.size, 2);
            assert.equal(typeof st.mode, 'number');
            assert.equal(typeof st.mtime, 'number');
            assert.equal(vol.stat('/bin').isDir, true);

            assert.deepEqual(
                vol
                    .readdir('/')
                    .map((e) => e.name)
                    .toSorted(),
                ['bin', 'empty'],
            );
            assert.deepEqual(
                vol
                    .readdir('/bin')
                    .map((e) => e.name)
                    .toSorted(),
                ['tool', 'zero'],
            );

            assert.throws(() => vol.stat('relative/path'), TypeError);
            assert.throws(() => vol.mkdir('/bad', 0o1000), RangeError);
            assert.throws(() => vol.readFile('/bin'));
            assert.throws(() => vol.readdir('/bin/tool'));

            vol.remove('/bin/zero');
            assert.throws(() => vol.stat('/bin/zero'));
        }

        // Persists across remounts and allows concurrent volumes.
        const second = Buffer.alloc(2 * 1024 * 1024);
        addon.formatVolume(second, 'fat');
        using vol = addon.mountVolume(buf, 'fat');
        using other = addon.mountVolume(second, 'fat');
        assert.deepEqual(vol.readFile('/bin/tool'), Buffer.from('v2'));
        other.writeFile('/ping', Buffer.from('pong'));
        assert.deepEqual(other.readFile('/ping'), Buffer.from('pong'));
    });

    it('enforces disposal, detached/resized buffer safety, and slot release on throw', () => {
        const buf = Buffer.alloc(2 * 1024 * 1024);
        addon.formatVolume(buf, 'fat');

        let escaped: FsVolume | undefined;
        {
            using vol = addon.mountVolume(buf, 'fat');
            escaped = vol;
        }
        assert.ok(escaped !== undefined);
        assert.doesNotThrow(() => escaped[Symbol.dispose]());
        assert.throws(() => escaped.stat('/'), /volume handle is closed/);

        // Exceed FF_VOLUMES (8) across throwing scopes to prove deterministic unmount.
        for (let i = 0; i < 12; ++i) {
            assert.throws(() => {
                using _vol = addon.mountVolume(buf, 'fat');
                throw new Error(`boom-${i}`);
            }, /boom-/);
        }

        const ab = new ArrayBuffer(2 * 1024 * 1024);
        const view = new Uint8Array(ab);
        addon.formatVolume(view, 'fat');
        {
            using vol = addon.mountVolume(view, 'fat');
            ab.transfer();
            assert.throws(() => vol.stat('/'), /volume backing buffer is detached/);
        }

        const resizable = new ArrayBuffer(2 * 1024 * 1024, { maxByteLength: 4 * 1024 * 1024 });
        const rView = new Uint8Array(resizable);
        addon.formatVolume(rView, 'fat');
        {
            using vol = addon.mountVolume(rView, 'fat');
            resizable.resize(3 * 1024 * 1024);
            assert.throws(() => vol.stat('/'), /volume backing buffer size changed/);
        }
    });
});
