export const DEFAULT_MAX_BUFFER_BYTES = 4 * 1024 * 1024;

const KTEST_PREFIX = '[ktest] ';
const CASE_RUN_RE = /^\[ RUN  \]\s+(\S+)(?:\s+\(timeout=(\d+)\s+ms\))?/;
const CASE_END_RE = /^\[ (?:PASS|FAIL|SKIP) \]\s+(\S+)/;

export interface TestOutputFilterOptions {
    readonly verbose: boolean;
    readonly maxBufferBytes: number;
    readonly onEmit: (text: string) => void;
    readonly onActivity: () => void;
    readonly onCaseStart?: (caseName: string, timeoutMs: number | undefined) => void;
    readonly onCaseEnd?: (caseName: string) => void;
}

/**
 * Line-oriented filter and state tracker for KTest v2 QEMU serial output.
 *
 * In quiet mode (`verbose: false`), output before the first `[ktest] ` line is
 * buffered in a bounded ring up to `maxBufferBytes` and suppressed on clean
 * runs. If the kernel crashes or times out before reaching `[ktest] `, callers
 * invoke `dumpPreKtestBuffer()` to surface the full boot log and panic trace.
 *
 * In verbose mode (`verbose: true`), chunks are streamed unfiltered while still
 * tracking KTest markers and emitting activity notifications for watchdogs.
 */
export class TestOutputFilter {
    readonly #verbose: boolean;
    readonly #maxBufferBytes: number;
    readonly #onEmit: (text: string) => void;
    readonly #onActivity: () => void;
    readonly #onCaseStart: ((caseName: string, timeoutMs: number | undefined) => void) | undefined;
    readonly #onCaseEnd: ((caseName: string) => void) | undefined;

    #ktestSeen = false;
    #lastRunningCase: string | undefined = undefined;
    #activeCase: string | undefined = undefined;
    #activeCaseTimeoutMs: number | undefined = undefined;
    #pendingLine = '';

    // Bounded FIFO queue of pre-[ktest] lines kept for early-boot crash dumps.
    #preKtestLines: string[] = [];
    #preKtestHead = 0;
    #preKtestBytes = 0;
    #bufferTruncated = false;

    constructor(options: TestOutputFilterOptions) {
        this.#verbose = options.verbose;
        this.#maxBufferBytes = options.maxBufferBytes;
        this.#onEmit = options.onEmit;
        this.#onActivity = options.onActivity;
        this.#onCaseStart = options.onCaseStart;
        this.#onCaseEnd = options.onCaseEnd;
    }

    get ktestSeen(): boolean {
        return this.#ktestSeen;
    }

    /** Most recent test case seen in a `[ RUN  ] <suite>.<name>` marker. */
    get lastRunningCase(): string | undefined {
        return this.#lastRunningCase;
    }

    /** Currently executing test case, cleared on PASS/FAIL/SKIP. */
    get activeCase(): string | undefined {
        return this.#activeCase;
    }

    /** Per-case timeout override in ms for the active case, if specified. */
    get activeCaseTimeoutMs(): number | undefined {
        return this.#activeCaseTimeoutMs;
    }

    /** Whether early pre-[ktest] lines were dropped due to `maxBufferBytes`. */
    get bufferTruncated(): boolean {
        return this.#bufferTruncated;
    }

    push(chunk: string): void {
        if (chunk.length === 0) {
            return;
        }
        this.#onActivity();
        if (this.#verbose) {
            this.#onEmit(chunk);
        }

        const combined = this.#pendingLine + chunk;
        let lineStart = 0;
        while (true) {
            const newlineIdx = combined.indexOf('\n', lineStart);
            if (newlineIdx === -1) {
                break;
            }
            const rawLine = combined.slice(lineStart, newlineIdx);
            this.#handleLine(rawLine, true);
            lineStart = newlineIdx + 1;
        }
        this.#pendingLine = combined.slice(lineStart);
    }

    /** Flush any trailing partial line without a terminating newline. */
    flush(): void {
        if (this.#pendingLine.length === 0) {
            return;
        }
        const trailing = this.#pendingLine;
        this.#pendingLine = '';
        this.#handleLine(trailing, false);
    }

    /**
     * Dump buffered pre-`[ktest] ` output when a quiet run fails or times out
     * before KTest output begins. Returns true if buffered output was written.
     */
    dumpPreKtestBuffer(write: (text: string) => void): boolean {
        this.flush();
        if (this.#verbose || this.#ktestSeen) {
            return false;
        }
        if (this.#preKtestHead >= this.#preKtestLines.length) {
            return false;
        }
        if (this.#bufferTruncated) {
            write('[seele-os] (earlier boot output truncated to buffer limit)\n');
        }
        for (let i = this.#preKtestHead; i < this.#preKtestLines.length; i += 1) {
            const line = this.#preKtestLines[i];
            if (line !== undefined) {
                write(line);
            }
        }
        this.#clearBuffer();
        return true;
    }

    /** Describe the last known test progress for timeout diagnostics. */
    describeProgress(): string {
        if (this.#activeCase !== undefined) {
            return `active case: ${this.#activeCase}`;
        }
        if (this.#lastRunningCase !== undefined) {
            return `last running case: ${this.#lastRunningCase}`;
        }
        if (this.#ktestSeen) {
            return 'no test case started yet';
        }
        return 'before [ktest] output started';
    }

    #handleLine(rawLine: string, hasNewline: boolean): void {
        const clean = rawLine.replaceAll('\r', '');
        const lineText = hasNewline ? `${clean}\n` : clean;

        if (!this.#ktestSeen && clean.startsWith(KTEST_PREFIX)) {
            this.#ktestSeen = true;
            this.#clearBuffer();
        }

        const runMatch = CASE_RUN_RE.exec(clean);
        if (runMatch?.[1] !== undefined) {
            const caseName = runMatch[1];
            const rawTimeout = runMatch[2];
            let timeoutMs: number | undefined = undefined;
            if (rawTimeout !== undefined) {
                const parsed = Number.parseInt(rawTimeout, 10);
                if (Number.isSafeInteger(parsed) && parsed > 0) {
                    timeoutMs = parsed;
                }
            }
            this.#lastRunningCase = caseName;
            this.#activeCase = caseName;
            this.#activeCaseTimeoutMs = timeoutMs;
            this.#onCaseStart?.(caseName, timeoutMs);
        } else {
            const endMatch = CASE_END_RE.exec(clean);
            if (endMatch?.[1] !== undefined) {
                this.#activeCase = undefined;
                this.#activeCaseTimeoutMs = undefined;
                this.#onCaseEnd?.(endMatch[1]);
            }
        }

        if (this.#verbose) {
            return;
        }

        if (this.#ktestSeen) {
            this.#onEmit(lineText);
        } else {
            this.#appendBuffer(lineText);
        }
    }

    #appendBuffer(entry: string): void {
        if (this.#maxBufferBytes <= 0) {
            this.#bufferTruncated = true;
            return;
        }

        let toStore = entry;
        let entryBytes = Buffer.byteLength(toStore, 'utf8');
        if (entryBytes > this.#maxBufferBytes) {
            const buf = Buffer.from(toStore, 'utf8');
            toStore = buf.subarray(buf.byteLength - this.#maxBufferBytes).toString('utf8');
            entryBytes = Buffer.byteLength(toStore, 'utf8');
            this.#clearBuffer();
            this.#bufferTruncated = true;
        }

        this.#preKtestLines.push(toStore);
        this.#preKtestBytes += entryBytes;

        while (
            this.#preKtestBytes > this.#maxBufferBytes &&
            this.#preKtestHead < this.#preKtestLines.length
        ) {
            const dropped = this.#preKtestLines[this.#preKtestHead];
            this.#preKtestHead += 1;
            if (dropped !== undefined) {
                this.#preKtestBytes -= Buffer.byteLength(dropped, 'utf8');
            }
            this.#bufferTruncated = true;
        }

        if (this.#preKtestHead > 1024 && this.#preKtestHead * 2 >= this.#preKtestLines.length) {
            this.#preKtestLines = this.#preKtestLines.slice(this.#preKtestHead);
            this.#preKtestHead = 0;
        }
    }

    #clearBuffer(): void {
        this.#preKtestLines = [];
        this.#preKtestHead = 0;
        this.#preKtestBytes = 0;
    }
}
