import { existsSync } from 'node:fs';

import type { BuildPaths } from './paths.ts';

export interface QemuCommand {
    readonly harts: number;
    readonly paths: BuildPaths;
    readonly append?: string;
}

/** Override with SEELE_QEMU=/path/to/qemu-system-riscv64 if needed. */
export function qemuBinary(): string {
    return process.env.SEELE_QEMU ?? 'qemu-system-riscv64';
}

/** Override with SEELE_BIOS=/path/to/firmware if needed; 'default' uses QEMU's bundled OpenSBI. */
export function biosOption(): string {
    return process.env.SEELE_BIOS ?? 'default';
}

export function qemuArgs({ harts, paths, append }: QemuCommand): string[] {
    const args = [
        ['-machine', 'virt', '-bios', biosOption(), '-m', '128M', '-smp', `${harts}`],
        ['-kernel', paths.kernelElf],
        ['-nographic', '-display', 'none', '-serial', 'stdio', '-monitor', 'none'],
        ['-global', 'virtio-mmio.force-legacy=false'],
        ['-drive', `file=${paths.diskImage},if=none,format=raw,id=x0`],
        ['-device', 'virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0'],
    ].flat();

    if (append !== undefined && append.length > 0) {
        args.push('-append', append);
    }

    return args;
}

export function assertArtifacts(paths: BuildPaths): void {
    if (!existsSync(paths.kernelElf)) {
        throw new Error(`missing ${paths.kernelElf}; build the kernel in ${paths.buildDir} first`);
    }
    if (!existsSync(paths.diskImage)) {
        throw new Error(`missing ${paths.diskImage}; create the disk in ${paths.buildDir} first`);
    }
}
