import { createHash, type Hash } from 'node:crypto';
import { existsSync, readdirSync, readFileSync, statSync } from 'node:fs';
import { mkdir, writeFile } from 'node:fs/promises';
import { dirname, isAbsolute, join, resolve } from 'node:path';

import { DISK_MARKER, DISK_SIZE } from './disk.ts';
import { parseManifest, type DirectoryTree, type Manifest } from './manifest.ts';

const STAMP_VERSION = 'v1';

export interface DiskCacheOptions {
    readonly configPath: string;
    readonly vars: Readonly<Record<string, string>>;
    readonly repoRoot: string;
    readonly diskImage: string;
    readonly scratchDiskImage: string;
    readonly stampPath: string;
    readonly extraInputs?: readonly string[];
}

export interface DiskStampResult {
    readonly stamp: string;
    readonly expectedDiskSize: number;
}

export interface DiskCacheCheck {
    readonly upToDate: boolean;
    readonly stamp: string;
}

function resolveHostPath(raw: string, repoRoot: string): string {
    return isAbsolute(raw) ? raw : resolve(repoRoot, raw);
}

function hashFile(hash: Hash, fsPath: string, hostPath: string): void {
    const st = statSync(hostPath);
    if (!st.isFile()) {
        throw new Error(`host path '${hostPath}' is not a regular file`);
    }
    const content = readFileSync(hostPath);
    const digest = createHash('sha256').update(content).digest('hex');
    hash.update(`file:${fsPath}:${hostPath}:${st.size}:${digest}\n`);
}

function hashHostDir(hash: Hash, fsBase: string, hostDir: string): void {
    const st = statSync(hostDir);
    if (!st.isDirectory()) {
        throw new Error(`host path '${hostDir}' is not a directory`);
    }
    hash.update(`hostDir:${fsBase}:${hostDir}\n`);
    for (const name of readdirSync(hostDir).toSorted()) {
        const childHost = join(hostDir, name);
        const childFs = fsBase === '/' ? `/${name}` : `${fsBase}/${name}`;
        const childStat = statSync(childHost);
        if (childStat.isDirectory()) {
            hashHostDir(hash, childFs, childHost);
        } else if (childStat.isFile()) {
            hashFile(hash, childFs, childHost);
        } else {
            throw new Error(`unsupported non-file/non-directory entry '${childHost}'`);
        }
    }
}

function hashTree(hash: Hash, tree: DirectoryTree, parentPath: string, repoRoot: string): void {
    for (const name of Object.keys(tree).toSorted()) {
        const entry = tree[name];
        if (entry === undefined) {
            continue;
        }
        const fsPath = parentPath === '/' ? `/${name}` : `${parentPath}/${name}`;
        switch (entry.kind) {
            case 'src':
                hashFile(hash, fsPath, resolveHostPath(entry.src, repoRoot));
                break;
            case 'content':
                hash.update(`content:${fsPath}:${entry.mode}:${entry.content}\n`);
                break;
            case 'hostDir':
                hashHostDir(hash, fsPath, resolveHostPath(entry.hostDir, repoRoot));
                break;
            case 'dir':
                hash.update(`dir:${fsPath}\n`);
                hashTree(hash, entry.entries, fsPath, repoRoot);
                break;
            default: {
                const exhaustive: never = entry;
                throw new Error(`unexpected tree entry: ${JSON.stringify(exhaustive)}`);
            }
        }
    }
}

function collectTrees(manifest: Manifest): readonly DirectoryTree[] {
    if (manifest.table === 'raw') {
        return [manifest.tree];
    }
    return manifest.partitions.map((p) => p.tree);
}

/**
 * Compute a deterministic SHA-256 stamp covering the resolved disk manifest,
 * every referenced host input file or directory, scratch disk constants, and
 * any additional caller-supplied input files (e.g. tooling scripts and addon).
 */
export function computeDiskStamp(
    configPath: string,
    vars: Readonly<Record<string, string>>,
    repoRoot: string,
    extraInputs: readonly string[] = [],
): DiskStampResult {
    const rawJson: unknown = JSON.parse(readFileSync(configPath, 'utf8'));
    const manifest = parseManifest(rawJson, { repoRoot, ...vars }, configPath);

    const hash = createHash('sha256');
    hash.update(`version:${STAMP_VERSION}\n`);
    hash.update(`manifest:${JSON.stringify(manifest)}\n`);
    hash.update(`scratch:${DISK_SIZE}:${JSON.stringify(DISK_MARKER)}\n`);

    for (const tree of collectTrees(manifest)) {
        hashTree(hash, tree, '/', repoRoot);
    }

    const sortedExtras = [
        ...new Set(extraInputs.map((raw) => resolveHostPath(raw, repoRoot))),
    ].toSorted();
    for (const hostPath of sortedExtras) {
        if (existsSync(hostPath)) {
            hashFile(hash, '<extra>', hostPath);
        } else {
            hash.update(`missing:<extra>:${hostPath}\n`);
        }
    }

    return {
        stamp: `${STAMP_VERSION}:${hash.digest('hex')}`,
        expectedDiskSize: manifest.size,
    };
}

/**
 * Check whether `diskImage` and `scratchDiskImage` already match the current
 * manifest, host source inputs, extra inputs, and stored stamp file.
 */
export function checkDiskCache(options: DiskCacheOptions): DiskCacheCheck {
    const { stamp, expectedDiskSize } = computeDiskStamp(
        options.configPath,
        options.vars,
        options.repoRoot,
        options.extraInputs,
    );

    if (
        !existsSync(options.diskImage) ||
        !existsSync(options.scratchDiskImage) ||
        !existsSync(options.stampPath)
    ) {
        return { upToDate: false, stamp };
    }

    if (
        statSync(options.diskImage).size !== expectedDiskSize ||
        statSync(options.scratchDiskImage).size !== DISK_SIZE
    ) {
        return { upToDate: false, stamp };
    }

    const saved = readFileSync(options.stampPath, 'utf8').trim();
    return { upToDate: saved === stamp, stamp };
}

/** Persist the disk cache stamp after building disk images. */
export async function writeDiskStamp(stampPath: string, stamp: string): Promise<void> {
    await mkdir(dirname(stampPath), { recursive: true });
    await writeFile(stampPath, `${stamp}\n`, 'utf8');
}
