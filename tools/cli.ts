import { spawn } from 'node:child_process';
import { mkdir } from 'node:fs/promises';
import { constants as osConstants } from 'node:os';
import { dirname, resolve } from 'node:path';

import cac from 'cac';
import { z } from 'zod';

import { DISK_MARKER, DISK_SIZE, createScratchDisk } from './lib/disk.ts';
import { buildImageFromManifest, type MkfsResult } from './lib/mkfs.ts';
import { ROOT_DIR, buildPaths } from './lib/paths.ts';
import { assertArtifacts, qemuArgs, qemuBinary, type QemuCommand } from './lib/qemu.ts';

const NonEmpty = z.string().trim().min(1);
const buildDirSchema = (fallback: string) => NonEmpty.default(fallback).transform(buildPaths);
const PositiveInt = z
    .union([z.number(), z.string().trim().regex(/^\d+$/).transform(Number)])
    .pipe(z.number().int().min(1).refine(Number.isSafeInteger));
const FilterToken = z
    .union([z.string(), z.number().transform(String)])
    .pipe(NonEmpty.regex(/^\S+$/, 'must not contain spaces'));

const VarRecord = z
    .preprocess(
        (v) => (v === undefined ? [] : Array.isArray(v) ? v : [v]),
        z.array(z.string().regex(/^[^=\s]+=.*$/s, 'expected key=value')),
    )
    .transform((entries) =>
        Object.fromEntries(
            entries.map((entry) => {
                const eq = entry.indexOf('=');
                return [entry.slice(0, eq), entry.slice(eq + 1)] as const;
            }),
        ),
    );

function parseOptions<T>(schema: z.ZodType<T>, raw: unknown): T {
    const parsed = schema.safeParse(raw);
    if (!parsed.success) {
        throw new Error(`invalid CLI options:\n${z.prettifyError(parsed.error)}`);
    }
    return parsed.data;
}

const cli = cac('seele-os');

cli.option('--build-dir <dir>', 'build directory, relative to the repository root');

cli.command('mkfs', 'Build a raw or GPT disk image from a JSON manifest')
    .option('--config <path>', 'path to the JSON image manifest')
    .option('--output <path>', 'output image file path')
    .option('--var <entry>', 'template variable assignment (key=value), repeatable')
    .example(
        '$ seele-os mkfs --config tools/disk.json --output build/qemu-virt/disk.img --var buildDir=build/qemu-virt',
    )
    .action(async (raw: unknown) => {
        const {
            config,
            output,
            var: vars,
        } = parseOptions(z.object({ config: NonEmpty, output: NonEmpty, var: VarRecord }), raw);
        printMkfsSummary(
            await buildImageFromManifest({
                configPath: resolve(config),
                outputPath: resolve(output),
                vars,
                repoRoot: ROOT_DIR,
            }),
        );
    });

cli.command('disk', 'Create disk.img (from tools/disk.json) and 1 MiB scratch.img in buildDir')
    .option('--config <path>', 'JSON disk manifest path', { default: 'tools/disk.json' })
    .example('$ seele-os disk --build-dir build/qemu-virt-debug')
    .action(async (raw: unknown) => {
        const { buildDir: paths, config } = parseOptions(
            z.object({
                buildDir: buildDirSchema('build/qemu-virt'),
                config: NonEmpty.default('tools/disk.json'),
            }),
            raw,
        );
        printMkfsSummary(
            await buildImageFromManifest({
                configPath: resolve(ROOT_DIR, config),
                outputPath: paths.diskImage,
                vars: { buildDir: paths.buildDir, repoRoot: ROOT_DIR },
                repoRoot: ROOT_DIR,
            }),
        );
        await mkdir(dirname(paths.scratchDiskImage), { recursive: true });
        await createScratchDisk(paths.scratchDiskImage);
        console.log(
            `[seele-os] scratch disk: ${paths.scratchDiskImage} (${DISK_SIZE} bytes, LBA 0: ${JSON.stringify(DISK_MARKER.trimEnd())})`,
        );
    });

cli.command('qemu', 'Boot kernel.elf with disk.img in QEMU')
    .option('--harts <n>', 'number of QEMU harts, a positive integer', { default: 1 })
    .option('--append <cmdline>', 'optional kernel command line (/chosen/bootargs)')
    .example('$ seele-os qemu --harts 4 --build-dir build/qemu-virt-debug')
    .action(async (raw: unknown) => {
        const {
            buildDir: paths,
            harts,
            append,
        } = parseOptions(
            z.object({
                buildDir: buildDirSchema('build/qemu-virt'),
                harts: PositiveInt,
                append: z.string().default(''),
            }),
            raw,
        );
        assertArtifacts(paths, { attachScratchDisk: false });
        console.log(`[seele-os] qemu: ${harts} hart(s), build: ${paths.buildDir}`);
        process.exitCode = await spawnQemu(
            { harts, paths, append, attachScratchDisk: false },
            { kind: 'none' },
        );
    });

cli.command('test', 'Boot a test-enabled kernel.elf in QEMU and check its exit status')
    .option('--harts <n>', 'number of QEMU harts, a positive integer', { default: 4 })
    .option('--filter <suite>', 'suite or suite.case filter (or "all")', { default: 'all' })
    .option('--timeout <ms>', 'watchdog timeout in milliseconds', { default: 30000 })
    .example('$ seele-os test --harts 4 --filter mm --build-dir build/qemu-virt-test')
    .action(async (raw: unknown) => {
        const {
            buildDir: paths,
            harts,
            filter,
            timeout,
        } = parseOptions(
            z.object({
                buildDir: buildDirSchema('build/qemu-virt-test'),
                harts: PositiveInt,
                filter: FilterToken,
                timeout: PositiveInt,
            }),
            raw,
        );
        assertArtifacts(paths, { attachScratchDisk: true });
        console.log(
            `[seele-os] test: ${harts} hart(s), filter: ${filter}, timeout: ${timeout} ms, build: ${paths.buildDir}`,
        );
        process.exitCode = await spawnQemu(
            { harts, paths, append: `test=${filter}`, attachScratchDisk: true },
            { kind: 'timeout', ms: timeout },
        );
    });

cli.help();

try {
    const parsed = cli.parse(process.argv, { run: false });
    if (cli.matchedCommand) {
        await cli.runMatchedCommand();
    } else if (!parsed.options.help) {
        cli.outputHelp();
    }
} catch (error) {
    console.error(`[seele-os] ${Error.isError(error) ? error.message : String(error)}`);
    process.exitCode = 1;
}

function printMkfsSummary(result: MkfsResult): void {
    console.log(
        `[seele-os] mkfs (${result.table}): ${result.outputPath} (${result.totalBytes} bytes)`,
    );
    for (const part of result.partitions) {
        console.log(
            `[seele-os]   ${part.name}: ${part.fs}, LBAs [${part.firstLba}, ${part.lastLba}] (${part.sizeBytes} bytes, ${part.dirCount} dirs, ${part.fileCount} files)`,
        );
    }
}

type Watchdog = { readonly kind: 'none' } | { readonly kind: 'timeout'; readonly ms: number };

async function spawnQemu(command: QemuCommand, watchdog: Watchdog): Promise<number> {
    const child = spawn(qemuBinary(), qemuArgs(command), { stdio: 'inherit' });
    const { promise, resolve: finish, reject } = Promise.withResolvers<number>();
    using cleanup = new DisposableStack();

    const forwardSignal = (signal: NodeJS.Signals): void => {
        if (child.exitCode === null && child.signalCode === null) {
            child.kill(signal);
        }
    };
    for (const signal of ['SIGINT', 'SIGTERM'] as const) {
        process.on(signal, forwardSignal);
        cleanup.defer(() => process.off(signal, forwardSignal));
    }

    child.once('error', reject);
    child.once('exit', (code, signal) => {
        finish(signal !== null ? 128 + (osConstants.signals[signal] ?? 1) : (code ?? 1));
    });

    if (watchdog.kind === 'timeout') {
        const timer = setTimeout(() => {
            console.error(
                `\n[seele-os] test timed out after ${watchdog.ms} ms; terminating QEMU (pid ${String(child.pid)})`,
            );
            child.kill('SIGTERM');
            setTimeout(() => child.kill('SIGKILL'), 2000).unref();
            finish(124);
        }, watchdog.ms);
        cleanup.defer(() => clearTimeout(timer));
    }

    return await promise;
}
