import { spawn } from 'node:child_process';
import { mkdir } from 'node:fs/promises';
import { constants as osConstants } from 'node:os';
import { dirname, resolve } from 'node:path';

import cac from 'cac';
import { z } from 'zod';

import { DISK_MARKER, DISK_SIZE, createScratchDisk } from './lib/disk.ts';
import { checkDiskCache, computeDiskStamp, writeDiskStamp } from './lib/disk_cache.ts';
import { defaultAddonPath } from './lib/fs_addon.ts';
import { buildImageFromManifest, type MkfsResult } from './lib/mkfs.ts';
import { ROOT_DIR, buildPaths } from './lib/paths.ts';
import {
    assertArtifacts,
    buildTestBootargs,
    qemuArgs,
    qemuBinary,
    type QemuCommand,
} from './lib/qemu.ts';
import { DEFAULT_MAX_BUFFER_BYTES, TestOutputFilter } from './lib/test_output.ts';

const DISK_TOOLING_INPUTS = [
    'tools/lib/mkfs.ts',
    'tools/lib/gpt.ts',
    'tools/lib/disk.ts',
    'tools/lib/image.ts',
    'tools/lib/manifest.ts',
    'tools/lib/disk_cache.ts',
] as const;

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
    .option('--if-changed', 'skip rebuilding when disk images match current manifest inputs', {
        default: false,
    })
    .example('$ seele-os disk --build-dir build/qemu-virt-debug')
    .example('$ seele-os disk --build-dir build/qemu-virt-test --if-changed')
    .action(async (raw: unknown) => {
        const {
            buildDir: paths,
            config,
            ifChanged,
        } = parseOptions(
            z.object({
                buildDir: buildDirSchema('build/qemu-virt'),
                config: NonEmpty.default('tools/disk.json'),
                ifChanged: z.boolean().default(false),
            }),
            raw,
        );
        const configPath = resolve(ROOT_DIR, config);
        const vars = { buildDir: paths.buildDir, repoRoot: ROOT_DIR };
        const stampPath = resolve(paths.buildDir, '.disk.stamp');
        const extraInputs = [
            defaultAddonPath(),
            ...DISK_TOOLING_INPUTS.map((rel) => resolve(ROOT_DIR, rel)),
        ];

        let stamp: string;
        if (ifChanged) {
            const cache = checkDiskCache({
                configPath,
                vars,
                repoRoot: ROOT_DIR,
                diskImage: paths.diskImage,
                scratchDiskImage: paths.scratchDiskImage,
                stampPath,
                extraInputs,
            });
            if (cache.upToDate) {
                console.log('[seele-os] disk images up to date; skipping mkfs');
                return;
            }
            stamp = cache.stamp;
        } else {
            stamp = computeDiskStamp(configPath, vars, ROOT_DIR, extraInputs).stamp;
        }

        printMkfsSummary(
            await buildImageFromManifest({
                configPath,
                outputPath: paths.diskImage,
                vars,
                repoRoot: ROOT_DIR,
            }),
        );
        await mkdir(dirname(paths.scratchDiskImage), { recursive: true });
        await createScratchDisk(paths.scratchDiskImage);
        console.log(
            `[seele-os] scratch disk: ${paths.scratchDiskImage} (${DISK_SIZE} bytes, LBA 0: ${JSON.stringify(DISK_MARKER.trimEnd())})`,
        );
        await writeDiskStamp(stampPath, stamp);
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
            { harts, paths, append, attachScratchDisk: false, snapshot: false },
            { kind: 'interactive' },
        );
    });

cli.command('test', 'Boot a test-enabled kernel.elf in QEMU and check its exit status')
    .option('--harts <n>', 'number of QEMU harts, a positive integer', { default: 4 })
    .option('--filter <expr>', 'suite/case filter expression (e.g. "all", "mm.*,-*death*")', {
        default: 'all',
    })
    .option('--timeout <ms>', 'total watchdog timeout in milliseconds', { default: 60000 })
    .option('--case-timeout <ms>', 'default per-case wall-clock and silence timeout in ms', {
        default: 15000,
    })
    .option('--list', 'list registered test cases and exit without running tests', {
        default: false,
    })
    .option('--verbose', 'keep kernel DEBUG logs and stream raw QEMU output', { default: false })
    .option('--fail-fast', 'stop after the first failing test case', { default: false })
    .example('$ seele-os test --harts 4 --filter mm.* --build-dir build/qemu-virt-test')
    .example('$ seele-os test --harts 1 --list --build-dir build/qemu-virt-test')
    .action(async (raw: unknown) => {
        const {
            buildDir: paths,
            harts,
            filter,
            timeout,
            caseTimeout,
            list,
            verbose,
            failFast,
        } = parseOptions(
            z.object({
                buildDir: buildDirSchema('build/qemu-virt-test'),
                harts: PositiveInt,
                filter: FilterToken,
                timeout: PositiveInt,
                caseTimeout: PositiveInt,
                list: z.boolean().default(false),
                verbose: z.boolean().default(false),
                failFast: z.boolean().default(false),
            }),
            raw,
        );
        assertArtifacts(paths, { attachScratchDisk: true });
        const append = buildTestBootargs({ filter, list, verbose, failFast });
        console.log(
            `[seele-os] test: ${harts} hart(s), filter: ${filter}, timeout: ${timeout} ms, case-timeout: ${caseTimeout} ms, build: ${paths.buildDir}`,
        );
        process.exitCode = await spawnQemu(
            { harts, paths, append, attachScratchDisk: true, snapshot: true },
            { kind: 'test', timeoutMs: timeout, caseTimeoutMs: caseTimeout, verbose },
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

type QemuRunMode =
    | { readonly kind: 'interactive' }
    | {
          readonly kind: 'test';
          readonly timeoutMs: number;
          readonly caseTimeoutMs: number;
          readonly verbose: boolean;
      };

async function spawnQemu(command: QemuCommand, mode: QemuRunMode): Promise<number> {
    if (mode.kind === 'interactive') {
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

        return await promise;
    }

    const child = spawn(qemuBinary(), qemuArgs(command), { stdio: ['ignore', 'pipe', 'pipe'] });
    const { promise, resolve: finish, reject } = Promise.withResolvers<number>();
    using cleanup = new DisposableStack();

    let settled = false;
    let totalTimer: NodeJS.Timeout | undefined = undefined;
    let caseTimer: NodeJS.Timeout | undefined = undefined;
    let silenceTimer: NodeJS.Timeout | undefined = undefined;

    const clearCaseTimer = (): void => {
        if (caseTimer !== undefined) {
            clearTimeout(caseTimer);
            caseTimer = undefined;
        }
    };

    const clearWatchdogs = (): void => {
        if (totalTimer !== undefined) {
            clearTimeout(totalTimer);
            totalTimer = undefined;
        }
        clearCaseTimer();
        if (silenceTimer !== undefined) {
            clearTimeout(silenceTimer);
            silenceTimer = undefined;
        }
    };
    cleanup.defer(clearWatchdogs);

    const terminateQemu = (reason: string): void => {
        if (settled) {
            return;
        }
        settled = true;
        clearWatchdogs();
        filter.flush();
        if (!mode.verbose && !filter.ktestSeen) {
            process.stderr.write(
                `\n[seele-os] ${reason} before [ktest] output; dumping boot log:\n`,
            );
            filter.dumpPreKtestBuffer((text) => {
                process.stderr.write(text);
            });
        }
        console.error(
            `\n[seele-os] ${reason} (${filter.describeProgress()}); terminating QEMU (pid ${String(child.pid)})`,
        );
        child.kill('SIGTERM');
        setTimeout(() => child.kill('SIGKILL'), 2000).unref();
        finish(124);
    };

    const resetSilenceTimer = (): void => {
        if (settled) {
            return;
        }
        if (silenceTimer !== undefined) {
            clearTimeout(silenceTimer);
        }
        const delayMs = Math.max(mode.caseTimeoutMs, filter.activeCaseTimeoutMs ?? 0);
        silenceTimer = setTimeout(() => {
            terminateQemu(`test case timed out after ${delayMs} ms of silence`);
        }, delayMs);
    };

    const startCaseTimer = (caseName: string, timeoutMs: number | undefined): void => {
        if (settled) {
            return;
        }
        clearCaseTimer();
        const delayMs = timeoutMs ?? mode.caseTimeoutMs;
        caseTimer = setTimeout(() => {
            terminateQemu(`test case '${caseName}' timed out after ${delayMs} ms`);
        }, delayMs);
        resetSilenceTimer();
    };

    const filter = new TestOutputFilter({
        verbose: mode.verbose,
        maxBufferBytes: DEFAULT_MAX_BUFFER_BYTES,
        onEmit: (text) => {
            process.stdout.write(text);
        },
        onActivity: resetSilenceTimer,
        onCaseStart: startCaseTimer,
        onCaseEnd: () => {
            clearCaseTimer();
            resetSilenceTimer();
        },
    });

    const forwardSignal = (signal: NodeJS.Signals): void => {
        if (child.exitCode === null && child.signalCode === null) {
            child.kill(signal);
        }
    };
    for (const signal of ['SIGINT', 'SIGTERM'] as const) {
        process.on(signal, forwardSignal);
        cleanup.defer(() => process.off(signal, forwardSignal));
    }

    child.stdout.setEncoding('utf8');
    child.stdout.on('data', (chunk: string) => {
        if (!settled) {
            filter.push(chunk);
        }
    });

    child.stderr.setEncoding('utf8');
    child.stderr.on('data', (chunk: string) => {
        if (!settled) {
            resetSilenceTimer();
            process.stderr.write(chunk);
        }
    });

    totalTimer = setTimeout(() => {
        terminateQemu(`test timed out after ${mode.timeoutMs} ms`);
    }, mode.timeoutMs);
    resetSilenceTimer();

    child.once('error', (error) => {
        if (!settled) {
            settled = true;
            clearWatchdogs();
            reject(error);
        }
    });

    child.once('close', (code, signal) => {
        if (settled) {
            return;
        }
        settled = true;
        clearWatchdogs();
        filter.flush();
        const exitCode = signal !== null ? 128 + (osConstants.signals[signal] ?? 1) : (code ?? 1);
        if (exitCode !== 0 && !mode.verbose && !filter.ktestSeen) {
            process.stderr.write(
                `\n[seele-os] kernel exited with status ${exitCode} before [ktest] output; dumping boot log:\n`,
            );
            filter.dumpPreKtestBuffer((text) => {
                process.stderr.write(text);
            });
        }
        finish(exitCode);
    });

    return await promise;
}
