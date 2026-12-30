import { resolve } from 'node:path';

export const ROOT_DIR = resolve(import.meta.dirname, '../..');

export interface BuildPaths {
    /** Absolute path of the CMake build directory. */
    readonly buildDir: string;
    readonly kernelElf: string;
    readonly diskImage: string;
    readonly scratchDiskImage: string;
}

/**
 * Resolve the artifacts a QEMU run needs from a build directory.
 *
 * `buildDir` is resolved against the repository root, so both relative
 * (`build/qemu-virt-debug`) and absolute paths work regardless of the current directory.
 */
export function buildPaths(buildDir: string): BuildPaths {
    const directory = resolve(ROOT_DIR, buildDir);
    return {
        buildDir: directory,
        kernelElf: resolve(directory, 'kernel.elf'),
        diskImage: resolve(directory, 'disk.img'),
        scratchDiskImage: resolve(directory, 'scratch.img'),
    };
}
