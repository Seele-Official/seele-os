declare module 'gpt' {
    interface GptOptions {
        readonly blockSize?: number;
        readonly guid?: string;
        readonly currentLBA?: bigint;
        readonly backupLBA?: bigint;
        readonly firstLBA?: bigint;
        readonly lastLBA?: bigint;
        readonly tableOffset?: bigint;
        readonly entries?: number;
        readonly entrySize?: number;
    }

    interface PartitionEntryOptions {
        readonly type?: string;
        readonly guid?: string;
        readonly name?: string;
        readonly firstLBA?: bigint;
        readonly lastLBA?: bigint;
        readonly attr?: bigint;
    }

    class PartitionEntry {
        type: string;
        guid: string;
        name: string;
        firstLBA: bigint;
        lastLBA: bigint;
        attr: bigint;
        constructor(options?: PartitionEntryOptions);
    }

    class GPT {
        static readonly GUID: { readonly ZERO: string };
        static readonly PartitionEntry: typeof PartitionEntry;
        static parse(buffer: Buffer, offset?: number): GPT;
        static parseBackup(buffer: Buffer, offset?: number): GPT;

        guid: string;
        currentLBA: bigint;
        backupLBA: bigint;
        firstLBA: bigint;
        lastLBA: bigint;
        tableOffset: bigint;
        partitions: PartitionEntry[];

        constructor(options?: GptOptions);
        verify(): boolean;
        write(buffer?: Buffer, offset?: number): Buffer;
        writeBackupFromPrimary(buffer?: Buffer, offset?: number): Buffer;
    }

    export = GPT;
}
