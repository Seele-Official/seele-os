import { createHash } from 'node:crypto';

import GPT from 'gpt';

import { SECTOR_SIZE } from './manifest.ts';

export const ALIGN_SECTORS = 2048; // 1 MiB
const GPT_ENTRIES = 128;
const GPT_ENTRY_SIZE = 128;
const GPT_ENTRY_SECTORS = (GPT_ENTRIES * GPT_ENTRY_SIZE) / SECTOR_SIZE; // 32
export const FIRST_USABLE_LBA = 2 + GPT_ENTRY_SECTORS; // 34
export const BACKUP_GPT_SECTORS = GPT_ENTRY_SECTORS + 1; // 33

export interface GptPartitionInput {
    readonly name: string;
    readonly type: string;
    readonly partGuid?: string | undefined;
    readonly size: number | 'remaining';
}

export interface PlannedGptPartition<T extends GptPartitionInput = GptPartitionInput> {
    readonly name: string;
    readonly typeGuid: string;
    readonly partGuid: string;
    readonly firstLba: number;
    readonly lastLba: number; // inclusive
    readonly sizeBytes: number;
    readonly source: T;
}

export interface GptLayoutPlan<T extends GptPartitionInput = GptPartitionInput> {
    readonly diskGuid: string;
    readonly firstUsableLba: number;
    readonly lastUsableLba: number;
    readonly planned: readonly PlannedGptPartition<T>[];
}

function resolveGuid(candidate: string | undefined, seed: string): string {
    return candidate !== undefined && candidate.toUpperCase() !== GPT.GUID.ZERO
        ? candidate.toUpperCase()
        : deterministicGuid(seed);
}

/**
 * Derive a deterministic RFC 4122 v4 uppercase GUID from `seed` via SHA-256 so
 * builds without explicit GUIDs are reproducible.
 */
export function deterministicGuid(seed: string): string {
    const bytes = Buffer.from(
        createHash('sha256').update(`seele-gpt:${seed}`).digest().subarray(0, 16),
    );
    bytes.writeUInt8((bytes.readUInt8(6) & 0x0f) | 0x40, 6);
    bytes.writeUInt8((bytes.readUInt8(8) & 0x3f) | 0x80, 8);
    const hex = bytes.toHex().toUpperCase();
    return `${hex.slice(0, 8)}-${hex.slice(8, 12)}-${hex.slice(12, 16)}-${hex.slice(16, 20)}-${hex.slice(20, 32)}`;
}

/**
 * Compute 1 MiB-aligned GPT partition LBA ranges within `[FIRST_USABLE_LBA, lastUsableLba]`
 * and fill omitted GUIDs deterministically. Assumes inputs were parsed by `parseManifest`.
 */
export function planGptPartitions<T extends GptPartitionInput>(
    totalBytes: number,
    partitions: readonly T[],
    diskGuid?: string,
): GptLayoutPlan<T> {
    const totalSectors = totalBytes / SECTOR_SIZE;
    if (totalSectors <= ALIGN_SECTORS + BACKUP_GPT_SECTORS) {
        throw new Error(`GPT image (${totalBytes} bytes) is too small for 1 MiB alignment + GPT`);
    }
    const lastUsableLba = totalSectors - BACKUP_GPT_SECTORS - 1;

    let currentLba = ALIGN_SECTORS;
    const planned: PlannedGptPartition<T>[] = [];

    for (const [index, part] of partitions.entries()) {
        if (part.size === 'remaining' && index !== partitions.length - 1) {
            throw new Error(
                `partitions[${index}]: "remaining" is only allowed on the last partition`,
            );
        }

        const firstLba = Math.ceil(currentLba / ALIGN_SECTORS) * ALIGN_SECTORS;
        const lastLba =
            part.size === 'remaining' ? lastUsableLba : firstLba + part.size / SECTOR_SIZE - 1;
        if (firstLba > lastUsableLba || lastLba > lastUsableLba) {
            throw new Error(
                `partitions[${index}] ('${part.name}') exceeds last usable LBA ${lastUsableLba}`,
            );
        }

        planned.push({
            name: part.name,
            typeGuid: part.type.toUpperCase(),
            partGuid: resolveGuid(
                part.partGuid,
                `part:${index}:${firstLba}:${lastLba}:${part.name}`,
            ),
            firstLba,
            lastLba,
            sizeBytes: (lastLba - firstLba + 1) * SECTOR_SIZE,
            source: part,
        });
        currentLba = lastLba + 1;
    }

    return {
        diskGuid: resolveGuid(diskGuid, `disk:${totalSectors}:${partitions.length}`),
        firstUsableLba: FIRST_USABLE_LBA,
        lastUsableLba,
        planned,
    };
}

/**
 * Encode protective MBR (LBA 0), primary GPT (LBA 1..33), and backup GPT
 * (final 33 sectors) in place inside `diskBuf`.
 */
export function writeGpt(
    diskBuf: Buffer,
    diskGuid: string,
    partitions: readonly PlannedGptPartition[],
): void {
    const totalSectors = diskBuf.length / SECTOR_SIZE;
    if (totalSectors <= FIRST_USABLE_LBA + BACKUP_GPT_SECTORS) {
        throw new Error(`GPT buffer (${diskBuf.length} bytes) is too small for GPT headers`);
    }

    // LBA 0: UEFI protective MBR covering [1, totalSectors - 1].
    const mbr = diskBuf.subarray(0, SECTOR_SIZE);
    mbr.fill(0);
    mbr.set([0x00, 0x00, 0x02, 0x00, 0xee, 0xff, 0xff, 0xff], 446);
    mbr.writeUInt32LE(1, 446 + 8);
    mbr.writeUInt32LE(Math.min(totalSectors - 1, 0xffffffff), 446 + 12);
    mbr.writeUInt16LE(0xaa55, 510);

    const gpt = new GPT({
        blockSize: SECTOR_SIZE,
        guid: diskGuid.toUpperCase(),
        currentLBA: 1n,
        backupLBA: BigInt(totalSectors - 1),
        firstLBA: BigInt(FIRST_USABLE_LBA),
        lastLBA: BigInt(totalSectors - BACKUP_GPT_SECTORS - 1),
        tableOffset: 2n,
        entries: GPT_ENTRIES,
        entrySize: GPT_ENTRY_SIZE,
    });

    gpt.partitions = partitions.map(
        (p) =>
            new GPT.PartitionEntry({
                type: p.typeGuid,
                guid: p.partGuid,
                name: p.name,
                firstLBA: BigInt(p.firstLba),
                lastLBA: BigInt(p.lastLba),
                attr: 0n,
            }),
    );

    // Exact 33-sector slices with offset=0 keep gpt@3.0.0 writes bounded.
    const primary = diskBuf.subarray(SECTOR_SIZE, FIRST_USABLE_LBA * SECTOR_SIZE);
    primary.fill(0);
    gpt.write(primary, 0);

    const backup = diskBuf.subarray(
        (totalSectors - BACKUP_GPT_SECTORS) * SECTOR_SIZE,
        totalSectors * SECTOR_SIZE,
    );
    backup.fill(0);
    gpt.writeBackupFromPrimary(backup, 0);
}
