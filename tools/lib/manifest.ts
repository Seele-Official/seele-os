import { z } from 'zod';

export const SECTOR_SIZE = 512;
export const MAX_NAME_LEN = 64;
export const MAX_PART_NAME_LEN = 36;
export const MAX_PARTITIONS = 16;
export const DEFAULT_FILE_MODE = 0o644;

const TYPE_GUID_ALIASES: Readonly<Record<string, string>> = {
    esp: 'C12A7328-F81F-11D2-BA4B-00A0C93EC93B',
    'riscv64-root': '72EC70A6-CF74-40E6-BD49-4BDA08E8F224',
};

const SIZE_MULTIPLIERS: Readonly<Record<string, number>> = {
    b: 1,
    k: 1024,
    kib: 1024,
    m: 1024 * 1024,
    mib: 1024 * 1024,
    g: 1024 * 1024 * 1024,
    gib: 1024 * 1024 * 1024,
    kb: 1000,
    mb: 1000 * 1000,
    gb: 1000 * 1000 * 1000,
};

const GUID_RE = /^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$/;
const SIZE_RE = /^(\d+)\s*(B|KiB|MiB|GiB|KB|MB|GB|K|M|G)?$/i;
const TEMPLATE_RE = /\$\{([^}]*)\}/g;

/**
 * Recursively expand `${var}` placeholders in JSON string values while leaving
 * object keys (`$src`, `$mode`, `$content`, `$hostDir`) intact.
 */
export function interpolateJsonVars(
    value: unknown,
    vars: Readonly<Record<string, string>>,
    path = '$',
): unknown {
    if (typeof value === 'string') {
        if (value.replace(TEMPLATE_RE, '').includes('${')) {
            throw new Error(`malformed/unclosed template placeholder at ${path}: ${value}`);
        }
        return value.replace(TEMPLATE_RE, (_m, rawName: string) => {
            const name = rawName.trim();
            const resolved = Object.hasOwn(vars, name) ? vars[name] : undefined;
            if (resolved === undefined) {
                throw new Error(`unresolved template variable '\${${rawName}}' at ${path}`);
            }
            return resolved;
        });
    }
    if (Array.isArray(value)) {
        return value.map((item, i) => interpolateJsonVars(item, vars, `${path}[${i}]`));
    }
    if (typeof value === 'object' && value !== null) {
        return Object.fromEntries(
            Object.entries(value).map(([k, v]) => [
                k,
                interpolateJsonVars(v, vars, `${path}.${k}`),
            ]),
        );
    }
    return value;
}

const NonEmpty = z.string().trim().min(1);

const GuidSchema = NonEmpty.regex(GUID_RE, 'invalid UUID').transform((s) => s.toUpperCase());

const SizeBytesSchema = z
    .union([
        z.number(),
        NonEmpty.regex(SIZE_RE, 'invalid size (expected e.g. "64MiB" or bytes)').transform((s) => {
            const [, amount = '0', unit = 'b'] = SIZE_RE.exec(s) ?? [];
            return Number(amount) * (SIZE_MULTIPLIERS[unit.toLowerCase()] ?? 0);
        }),
    ])
    .pipe(
        z
            .number()
            .int()
            .positive()
            .refine(
                (n) => Number.isSafeInteger(n) && n % SECTOR_SIZE === 0,
                `size must be a safe integer multiple of ${SECTOR_SIZE} bytes`,
            ),
    );

const ModeSchema = z
    .union([
        z.number(),
        NonEmpty.regex(/^0?[0-7]{3,4}$/, 'expected octal permission like "0755"').transform((s) =>
            Number.parseInt(s, 8),
        ),
    ])
    .pipe(z.number().int().min(0).max(0o777))
    .default(DEFAULT_FILE_MODE);

export const HostEntryNameSchema = z
    .string()
    .min(1)
    .max(MAX_NAME_LEN)
    .refine(
        (n) => n !== '.' && n !== '..' && !n.includes('/') && !n.includes('\0'),
        'invalid entry name',
    );

const EntryNameSchema = HostEntryNameSchema.refine(
    (n) => !n.startsWith('$'),
    'metadata key is not allowed as a directory entry name',
);

export type TreeEntry =
    | { readonly kind: 'src'; readonly src: string; readonly mode: number }
    | { readonly kind: 'content'; readonly content: string; readonly mode: number }
    | { readonly kind: 'hostDir'; readonly hostDir: string; readonly mode: number }
    | { readonly kind: 'dir'; readonly entries: DirectoryTree };

export type DirectoryTree = { readonly [name: string]: TreeEntry };

const DirectoryTreeSchema: z.ZodType<DirectoryTree> = z.record(
    EntryNameSchema,
    z.lazy(() => TreeEntrySchema),
);

const TreeEntrySchema: z.ZodType<TreeEntry> = z.union([
    NonEmpty.transform((src): TreeEntry => ({ kind: 'src', src, mode: DEFAULT_FILE_MODE })),
    z
        .strictObject({ $src: NonEmpty, $mode: ModeSchema })
        .transform(({ $src, $mode }): TreeEntry => ({ kind: 'src', src: $src, mode: $mode })),
    z
        .strictObject({ $content: z.string(), $mode: ModeSchema })
        .transform(({ $content, $mode }): TreeEntry => ({
            kind: 'content',
            content: $content,
            mode: $mode,
        })),
    z
        .strictObject({ $hostDir: NonEmpty, $mode: ModeSchema })
        .transform(({ $hostDir, $mode }): TreeEntry => ({
            kind: 'hostDir',
            hostDir: $hostDir,
            mode: $mode,
        })),
    DirectoryTreeSchema.transform((entries): TreeEntry => ({ kind: 'dir', entries })),
]);

const PartitionSchema = z.strictObject({
    name: NonEmpty.max(MAX_PART_NAME_LEN).regex(
        /^[\x01-\x7f]+$/,
        'partition name must contain only non-NUL ASCII',
    ),
    type: NonEmpty.transform((s) => TYPE_GUID_ALIASES[s.toLowerCase()] ?? s).pipe(GuidSchema),
    partGuid: GuidSchema.optional(),
    size: z.union([z.literal('remaining'), SizeBytesSchema]),
    fs: NonEmpty,
    label: z.string().max(11).default(''),
    tree: DirectoryTreeSchema.default({}),
});

export const ManifestSchema = z.union([
    z
        .strictObject({
            size: SizeBytesSchema,
            fs: NonEmpty,
            label: z.string().max(11).default(''),
            tree: DirectoryTreeSchema.default({}),
        })
        .transform((raw) => ({ table: 'raw' as const, ...raw })),
    z
        .strictObject({
            size: SizeBytesSchema,
            table: z.literal('gpt'),
            diskGuid: GuidSchema.optional(),
            partitions: z.array(PartitionSchema).min(1).max(MAX_PARTITIONS),
        })
        .refine(
            (m) => m.partitions.slice(0, -1).every((p) => p.size !== 'remaining'),
            '"remaining" is only allowed on the last partition',
        ),
]);

export type Manifest = z.infer<typeof ManifestSchema>;
export type PartitionManifest = z.infer<typeof PartitionSchema>;

export function parseManifest(
    raw: unknown,
    vars: Readonly<Record<string, string>>,
    sourceLabel = 'manifest',
): Manifest {
    const parsed = ManifestSchema.safeParse(interpolateJsonVars(raw, vars));
    if (!parsed.success) {
        throw new Error(`invalid manifest '${sourceLabel}':\n${z.prettifyError(parsed.error)}`);
    }
    return parsed.data;
}
