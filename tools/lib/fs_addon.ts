import { existsSync } from 'node:fs';
import { createRequire } from 'node:module';
import { resolve } from 'node:path';

import { ROOT_DIR } from './paths.ts';

export interface FsStatInfo {
    readonly name: string;
    readonly isDir: boolean;
    readonly size: number;
    readonly mode: number;
    readonly mtime: number;
}

export interface FsVolume extends Disposable {
    mkdir(path: string, mode?: number): void;
    writeFile(path: string, data: Uint8Array, mode?: number): void;
    readFile(path: string): Buffer;
    readdir(path: string): readonly FsStatInfo[];
    stat(path: string): FsStatInfo;
    remove(path: string): void;
}

export interface FsAddon {
    formatVolume(buffer: Uint8Array, fsType: string, label?: string): void;
    mountVolume(buffer: Uint8Array, fsType: string): FsVolume;
}

interface RawFsAddon {
    formatVolume(buffer: Uint8Array, fsType: string, label?: string): void;
    mountVolume(buffer: Uint8Array, fsType: string): object;
    unmountVolume(handle: object): void;
    mkdir(handle: object, path: string, mode?: number): void;
    writeFile(handle: object, path: string, data: Uint8Array, mode?: number): void;
    readFile(handle: object, path: string): Buffer;
    readdir(handle: object, path: string): readonly FsStatInfo[];
    stat(handle: object, path: string): FsStatInfo;
    remove(handle: object, path: string): void;
}

const RAW_METHODS = [
    'formatVolume',
    'mountVolume',
    'unmountVolume',
    'mkdir',
    'writeFile',
    'readFile',
    'readdir',
    'stat',
    'remove',
] as const;

function isRawFsAddon(value: unknown): value is RawFsAddon {
    return (
        typeof value === 'object' &&
        value !== null &&
        RAW_METHODS.every((name) => typeof Reflect.get(value, name) === 'function')
    );
}

export function defaultAddonPath(): string {
    return resolve(ROOT_DIR, 'build-host/seele_fs_napi.node');
}

export function loadFsAddon(addonPath: string = defaultAddonPath()): FsAddon {
    if (!existsSync(addonPath)) {
        throw new Error(
            `missing host N-API addon ${addonPath}; build it with 'pixi run -e host build-napi'`,
        );
    }
    const loaded: unknown = createRequire(import.meta.url)(addonPath);
    if (!isRawFsAddon(loaded)) {
        throw new Error(`invalid host N-API addon at ${addonPath}`);
    }
    return {
        formatVolume: loaded.formatVolume,
        mountVolume(buffer: Uint8Array, fsType: string): FsVolume {
            const handle = loaded.mountVolume(buffer, fsType);
            return {
                mkdir: (path, mode) => loaded.mkdir(handle, path, mode),
                writeFile: (path, data, mode) => loaded.writeFile(handle, path, data, mode),
                readFile: (path) => loaded.readFile(handle, path),
                readdir: (path) => loaded.readdir(handle, path),
                stat: (path) => loaded.stat(handle, path),
                remove: (path) => loaded.remove(handle, path),
                [Symbol.dispose]: () => loaded.unmountVolume(handle),
            };
        },
    };
}
