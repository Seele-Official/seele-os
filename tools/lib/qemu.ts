import { existsSync } from 'node:fs';

import type { BuildPaths } from './paths.ts';

export interface QemuCommand {
    readonly harts: number;
    readonly paths: BuildPaths;
    readonly append: string;
    readonly attachScratchDisk: boolean;
    readonly snapshot: boolean;
}

export interface TestBootargsOptions {
    readonly filter: string;
    readonly list: boolean;
    readonly verbose: boolean;
    readonly failFast: boolean;
}

/** Build the kernel `/chosen/bootargs` command line for a KTest v2 run. */
export function buildTestBootargs({
    filter,
    list,
    verbose,
    failFast,
}: TestBootargsOptions): string {
    const tokens = [`test=${filter}`];
    if (list) {
        tokens.push('test_list=1');
    }
    if (verbose) {
        tokens.push('test_verbose=1');
    }
    if (failFast) {
        tokens.push('test_fail_fast=1');
    }
    return tokens.join(' ');
}

/** Override with SEELE_QEMU=/path/to/qemu-system-riscv64 if needed. */
export function qemuBinary(): string {
    return process.env.SEELE_QEMU ?? 'qemu-system-riscv64';
}

/** Override with SEELE_BIOS=/path/to/firmware if needed; 'default' uses QEMU's bundled OpenSBI. */
export function biosOption(): string {
    return process.env.SEELE_BIOS ?? 'default';
}

export function qemuArgs({
    harts,
    paths,
    append,
    attachScratchDisk,
    snapshot,
}: QemuCommand): readonly string[] {
    const snapshotOpt = snapshot ? ',snapshot=on' : '';

    // On QEMU RISC-V virt, FDT enumerates virtio-mmio-bus.7 (@10008000) first
    // down to virtio-mmio-bus.0 (@10001000) last. Attach the primary system
    // disk on bus.7 (blk0) and optional scratch test disk on bus.6 (blk1).
    const args = [
        ['-machine', 'virt', '-bios', biosOption(), '-m', '128M', '-smp', `${harts}`],
        ['-kernel', paths.kernelElf],
        ['-nographic', '-display', 'none', '-serial', 'stdio', '-monitor', 'none'],
        ['-global', 'virtio-mmio.force-legacy=false'],
        ['-drive', `file=${paths.diskImage},if=none,format=raw,id=x0${snapshotOpt}`],
        ['-device', 'virtio-blk-device,drive=x0,bus=virtio-mmio-bus.7'],
    ].flat();

    if (attachScratchDisk) {
        args.push(
            '-drive',
            `file=${paths.scratchDiskImage},if=none,format=raw,id=x1${snapshotOpt}`,
            '-device',
            'virtio-blk-device,drive=x1,bus=virtio-mmio-bus.6',
        );
    }

    if (append.length > 0) {
        args.push('-append', append);
    }

    return args;
}

export function assertArtifacts(
    paths: BuildPaths,
    { attachScratchDisk }: { readonly attachScratchDisk: boolean },
): void {
    const required: readonly (readonly [path: string, hint: string])[] = [
        [paths.kernelElf, `build the kernel in ${paths.buildDir} first`],
        [paths.diskImage, `create the disk in ${paths.buildDir} first`],
        ...(attachScratchDisk
            ? ([[paths.scratchDiskImage, `create the disk in ${paths.buildDir} first`]] as const)
            : []),
    ];

    for (const [filePath, hint] of required) {
        if (!existsSync(filePath)) {
            throw new Error(`missing ${filePath}; ${hint}`);
        }
    }
}
