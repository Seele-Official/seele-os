import { randomBytes } from 'node:crypto';
import { mkdir, open, rename, unlink } from 'node:fs/promises';
import { basename, dirname, join } from 'node:path';

const CHUNK_SIZE = 64 * 1024;

/**
 * Atomically persist `data` as a sparse file at `outputPath` by truncating a
 * sibling temporary file, writing only non-zero chunks, and renaming it in place.
 */
export async function writeSparseImageAtomic(
    outputPath: string,
    data: Uint8Array,
    chunkSize = CHUNK_SIZE,
): Promise<void> {
    const dir = dirname(outputPath);
    await mkdir(dir, { recursive: true });

    const tmpPath = join(
        dir,
        `.${basename(outputPath)}.${process.pid}.${randomBytes(6).toHex()}.tmp`,
    );
    const fullBuf = Buffer.from(data.buffer, data.byteOffset, data.byteLength);

    await using rollback = new AsyncDisposableStack();
    rollback.defer(async () => {
        await unlink(tmpPath).catch(() => {});
    });

    {
        await using handle = await open(tmpPath, 'w');
        await handle.truncate(fullBuf.length);

        for (let offset = 0; offset < fullBuf.length; offset += chunkSize) {
            const chunk = fullBuf.subarray(offset, Math.min(offset + chunkSize, fullBuf.length));
            if (!chunk.some((b) => b !== 0)) {
                continue;
            }
            for (let written = 0; written < chunk.length;) {
                const { bytesWritten } = await handle.write(
                    chunk,
                    written,
                    chunk.length - written,
                    offset + written,
                );
                if (bytesWritten === 0) {
                    throw new Error(`short write to '${tmpPath}' at offset ${offset + written}`);
                }
                written += bytesWritten;
            }
        }
    }

    await rename(tmpPath, outputPath);
    rollback.move();
}
