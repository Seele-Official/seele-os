import assert from 'node:assert/strict';
import { describe, it } from 'node:test';

import GPT from 'gpt';

import {
    ALIGN_SECTORS,
    BACKUP_GPT_SECTORS,
    FIRST_USABLE_LBA,
    deterministicGuid,
    planGptPartitions,
    writeGpt,
} from '../lib/gpt.ts';
import { SECTOR_SIZE } from '../lib/manifest.ts';

const ESP_TYPE = 'C12A7328-F81F-11D2-BA4B-00A0C93EC93B';
const ROOT_TYPE = '72EC70A6-CF74-40E6-BD49-4BDA08E8F224';

describe('gpt layout & writer', () => {
    it('generates deterministic RFC 4122 v4 GUIDs', () => {
        const a = deterministicGuid('disk:131072:1');
        assert.equal(a, deterministicGuid('disk:131072:1'));
        assert.notEqual(a, deterministicGuid('disk:131072:2'));
        assert.match(a, /^[0-9A-F]{8}-[0-9A-F]{4}-4[0-9A-F]{3}-[89AB][0-9A-F]{3}-[0-9A-F]{12}$/);
    });

    it('plans 1 MiB-aligned partitions and rejects invalid sizes', () => {
        const totalBytes = 64 * 1024 * 1024;
        const plan = planGptPartitions(totalBytes, [
            { name: 'esp', type: ESP_TYPE, size: 16 * 1024 * 1024 },
            { name: 'rootfs', type: ROOT_TYPE, size: 'remaining' },
        ]);

        assert.equal(plan.firstUsableLba, FIRST_USABLE_LBA);
        assert.equal(plan.lastUsableLba, totalBytes / SECTOR_SIZE - BACKUP_GPT_SECTORS - 1);
        const [esp, root] = plan.planned;
        assert.ok(esp !== undefined && root !== undefined);
        assert.equal(esp.firstLba, ALIGN_SECTORS);
        assert.equal(esp.sizeBytes, 16 * 1024 * 1024);
        assert.equal(root.firstLba % ALIGN_SECTORS, 0);
        assert.equal(root.lastLba, plan.lastUsableLba);

        assert.throws(() =>
            planGptPartitions(totalBytes, [
                { name: 'a', type: ESP_TYPE, size: 'remaining' },
                { name: 'b', type: ROOT_TYPE, size: 1024 * 1024 },
            ]),
        );
        assert.throws(() =>
            planGptPartitions(totalBytes, [{ name: 'big', type: ROOT_TYPE, size: totalBytes }]),
        );
    });

    it('writes protective MBR, primary GPT, and backup GPT reproducibly', () => {
        const totalBytes = 64 * 1024 * 1024;
        const totalSectors = totalBytes / SECTOR_SIZE;
        const customDiskGuid = '11223344-5566-4778-899A-BBCCDDEEFF00';
        const customPartGuid = 'AABBCCDD-1122-4334-9556-778899AABBCC';

        const diskBuf = Buffer.alloc(totalBytes);
        const { diskGuid, planned } = planGptPartitions(
            totalBytes,
            [
                { name: 'esp', type: ESP_TYPE, partGuid: customPartGuid, size: 16 * 1024 * 1024 },
                { name: 'rootfs', type: ROOT_TYPE, size: 'remaining' },
            ],
            customDiskGuid,
        );
        writeGpt(diskBuf, diskGuid, planned);

        // Protective MBR (LBA 0)
        assert.equal(diskBuf.readUInt16LE(510), 0xaa55);
        assert.equal(diskBuf.readUInt8(446 + 4), 0xee);
        assert.equal(diskBuf.readUInt32LE(446 + 8), 1);
        assert.equal(diskBuf.readUInt32LE(446 + 12), totalSectors - 1);

        // Primary & backup GPT
        const primary = GPT.parse(diskBuf.subarray(SECTOR_SIZE, FIRST_USABLE_LBA * SECTOR_SIZE), 0);
        assert.equal(primary.verify(), true);
        assert.equal(primary.guid, customDiskGuid);
        assert.equal(primary.partitions.length, 2);
        assert.equal(primary.partitions[0]?.guid, customPartGuid);
        assert.equal(primary.partitions[1]?.name, 'rootfs');

        const backup = GPT.parseBackup(
            diskBuf.subarray((totalSectors - BACKUP_GPT_SECTORS) * SECTOR_SIZE, totalBytes),
            0,
        );
        assert.equal(backup.verify(), true);
        assert.equal(backup.guid, customDiskGuid);
        assert.equal(backup.backupLBA, 1n);
        assert.equal(backup.partitions.length, 2);

        // Reproducible bytes when GUIDs are omitted
        const small = 4 * 1024 * 1024;
        const a = Buffer.alloc(small);
        const b = Buffer.alloc(small);
        const pA = planGptPartitions(small, [{ name: 'r', type: ROOT_TYPE, size: 'remaining' }]);
        const pB = planGptPartitions(small, [{ name: 'r', type: ROOT_TYPE, size: 'remaining' }]);
        writeGpt(a, pA.diskGuid, pA.planned);
        writeGpt(b, pB.diskGuid, pB.planned);
        assert.equal(a.equals(b), true);
    });
});
