import { readdirSync, readFileSync, statSync } from 'node:fs';
import { isAbsolute, join, resolve } from 'node:path';

import { z } from 'zod';

import { loadFsAddon, type FsVolume } from './fs_addon.ts';
import { planGptPartitions, writeGpt } from './gpt.ts';
import { writeSparseImageAtomic } from './image.ts';
import { HostEntryNameSchema, SECTOR_SIZE, parseManifest, type DirectoryTree } from './manifest.ts';
import { ROOT_DIR } from './paths.ts';

export interface MkfsPartitionSummary {
    readonly name: string;
    readonly fs: string;
    readonly firstLba: number;
    readonly lastLba: number;
    readonly sizeBytes: number;
    readonly dirCount: number;
    readonly fileCount: number;
}

export interface MkfsResult {
    readonly outputPath: string;
    readonly totalBytes: number;
    readonly table: 'gpt' | 'raw';
    readonly partitions: readonly MkfsPartitionSummary[];
}

export interface BuildImageOptions {
    readonly configPath: string;
    readonly outputPath: string;
    readonly vars?: Readonly<Record<string, string>>;
    readonly repoRoot?: string;
    readonly addonPath?: string;
}

interface PartitionTarget {
    readonly name: string;
    readonly fs: string;
    readonly label: string;
    readonly tree: DirectoryTree;
    readonly firstLba: number;
    readonly lastLba: number;
}

function joinFsPath(parent: string, name: string): string {
    return parent === '/' ? `/${name}` : `${parent}/${name}`;
}

function resolveHostPath(raw: string, repoRoot: string): string {
    return isAbsolute(raw) ? raw : resolve(repoRoot, raw);
}

function importHostDir(
    vol: FsVolume,
    hostDir: string,
    fsBase: string,
    mode: number,
    counts: { dirCount: number; fileCount: number },
): void {
    for (const name of readdirSync(hostDir).toSorted()) {
        const parsed = HostEntryNameSchema.safeParse(name);
        if (!parsed.success) {
            throw new Error(
                `invalid host entry '${name}' under '${fsBase}':\n${z.prettifyError(parsed.error)}`,
            );
        }
        const childHost = join(hostDir, name);
        const childFs = joinFsPath(fsBase, name);
        const st = statSync(childHost);
        if (st.isDirectory()) {
            vol.mkdir(childFs);
            counts.dirCount += 1;
            importHostDir(vol, childHost, childFs, mode, counts);
        } else if (st.isFile()) {
            vol.writeFile(childFs, readFileSync(childHost), mode);
            counts.fileCount += 1;
        } else {
            throw new Error(`unsupported non-file/non-directory entry '${childHost}'`);
        }
    }
}

function populateVolume(
    vol: FsVolume,
    tree: DirectoryTree,
    repoRoot: string,
): { dirCount: number; fileCount: number } {
    const counts = { dirCount: 0, fileCount: 0 };

    const walk = (node: DirectoryTree, parentPath: string): void => {
        for (const [name, entry] of Object.entries(node)) {
            const fsPath = joinFsPath(parentPath, name);
            switch (entry.kind) {
                case 'src': {
                    const hostPath = resolveHostPath(entry.src, repoRoot);
                    if (!statSync(hostPath).isFile()) {
                        throw new Error(`host path '${hostPath}' is not a regular file`);
                    }
                    vol.writeFile(fsPath, readFileSync(hostPath), entry.mode);
                    counts.fileCount += 1;
                    break;
                }
                case 'content':
                    vol.writeFile(fsPath, Buffer.from(entry.content, 'utf8'), entry.mode);
                    counts.fileCount += 1;
                    break;
                case 'hostDir': {
                    const hostDir = resolveHostPath(entry.hostDir, repoRoot);
                    if (!statSync(hostDir).isDirectory()) {
                        throw new Error(`host path '${hostDir}' is not a directory`);
                    }
                    vol.mkdir(fsPath);
                    counts.dirCount += 1;
                    importHostDir(vol, hostDir, fsPath, entry.mode, counts);
                    break;
                }
                case 'dir':
                    vol.mkdir(fsPath);
                    counts.dirCount += 1;
                    walk(entry.entries, fsPath);
                    break;
                default: {
                    const exhaustive: never = entry;
                    throw new Error(`unexpected tree entry: ${JSON.stringify(exhaustive)}`);
                }
            }
        }
    };

    walk(tree, '/');
    return counts;
}

export async function buildImageFromManifest(options: BuildImageOptions): Promise<MkfsResult> {
    const repoRoot = options.repoRoot ?? ROOT_DIR;
    const rawJson: unknown = JSON.parse(readFileSync(options.configPath, 'utf8'));
    const manifest = parseManifest(rawJson, { repoRoot, ...options.vars }, options.configPath);

    const totalBytes = manifest.size;
    const outputPath = resolve(options.outputPath);
    const addon = loadFsAddon(options.addonPath);
    const diskBuf = Buffer.alloc(totalBytes);

    let targets: readonly PartitionTarget[];
    if (manifest.table === 'raw') {
        targets = [
            {
                name: manifest.label.length > 0 ? manifest.label : 'raw',
                fs: manifest.fs,
                label: manifest.label,
                tree: manifest.tree,
                firstLba: 0,
                lastLba: totalBytes / SECTOR_SIZE - 1,
            },
        ];
    } else {
        const { diskGuid, planned } = planGptPartitions(
            totalBytes,
            manifest.partitions,
            manifest.diskGuid,
        );
        writeGpt(diskBuf, diskGuid, planned);
        targets = planned.map((p) => ({
            name: p.name,
            fs: p.source.fs,
            label: p.source.label,
            tree: p.source.tree,
            firstLba: p.firstLba,
            lastLba: p.lastLba,
        }));
    }

    const partitions = targets.map((target): MkfsPartitionSummary => {
        const slice = diskBuf.subarray(
            target.firstLba * SECTOR_SIZE,
            (target.lastLba + 1) * SECTOR_SIZE,
        );
        addon.formatVolume(slice, target.fs, target.label);
        using vol = addon.mountVolume(slice, target.fs);
        const counts = populateVolume(vol, target.tree, repoRoot);
        return {
            name: target.name,
            fs: target.fs,
            firstLba: target.firstLba,
            lastLba: target.lastLba,
            sizeBytes: slice.byteLength,
            ...counts,
        };
    });

    await writeSparseImageAtomic(outputPath, diskBuf);
    return { outputPath, totalBytes, table: manifest.table, partitions };
}
