/**
 * The phone's own record of every clip it knows about.
 *
 * The hat's listing is not a library: clips leave it when they are deleted or
 * reclaimed after an ack, and it is unreachable whenever the hat is off. So the
 * app keeps one entry per clip here, saved to disk, and the hat's listing is
 * merged into it. A downloaded clip stays visible and playable with the hat
 * off, and its time is never lost once known.
 *
 * Identity is `{id}_{bytes}`, not the hat's id alone: the hat numbers clips
 * from the highest id still on its card, so after a delete or a card wipe a
 * new clip can reuse an old id. Two different 60-second clips with the same id
 * and the same size to the byte do not happen in practice.
 *
 * Everything in this file is pure, so the merge rules run under vitest.
 */

import type { ClipMeta } from '../device/types';

export type TimeSource =
  /** The hat stamped it: exact. */
  | 'hat'
  /** Saved before the hat's clock was set, and the hat never fixed it. */
  | 'before';

export interface LibraryEntry {
  key: string;
  meta: ClipMeta;
  /** In the hat's latest listing. */
  onHat: boolean;
  /** A verified copy is on this phone. */
  local: boolean;
  /**
   * Wall-clock time of the press, or 0. With `timeSource: 'before'` this is
   * the first time the phone saw the clip, which is an upper bound.
   */
  timeMs: number;
  timeSource: TimeSource;
  /** When this phone first saw the clip in a listing. */
  firstSeenMs: number;
}

export type Library = Record<string, LibraryEntry>;

export function clipKey(meta: Pick<ClipMeta, 'id' | 'bytes'>): string {
  return `${meta.id}_${meta.bytes}`;
}

/**
 * Fold the hat's listing into the library.
 *
 * - Clips in the listing are on the hat; everything else is not.
 * - A clip that is neither on the hat nor on the phone is gone, and dropped.
 * - The hat's time wins when it has one. Otherwise a time we already had is
 *   kept, and a clip we never had a time for is marked "before" first sight.
 */
export function mergeListing(lib: Library, listing: ClipMeta[], nowMs: number): Library {
  const next: Library = {};
  const seen = new Set<string>();

  for (const meta of listing) {
    const key = clipKey(meta);
    if (seen.has(key)) continue;
    seen.add(key);
    const old = lib[key];
    const firstSeenMs = old?.firstSeenMs ?? nowMs;

    let timeMs: number;
    let timeSource: TimeSource;
    if (meta.created_unix_ms > 0) {
      timeMs = meta.created_unix_ms;
      timeSource = 'hat';
    } else if (old && old.timeMs > 0) {
      timeMs = old.timeMs;
      timeSource = old.timeSource;
    } else {
      timeMs = firstSeenMs;
      timeSource = 'before';
    }

    next[key] = {
      key,
      meta: { ...meta, created_unix_ms: timeSource === 'hat' ? timeMs : 0 },
      onHat: true,
      local: old?.local ?? false,
      timeMs,
      timeSource,
      firstSeenMs,
    };
  }

  for (const [key, e] of Object.entries(lib)) {
    if (seen.has(key)) continue;
    if (e.local) next[key] = e.onHat ? { ...e, onHat: false } : e;
  }
  return next;
}

/** Newest first; ties broken by id so the order never jumps between renders. */
export function sortedEntries(lib: Library): LibraryEntry[] {
  return Object.values(lib).sort(
    (a, b) => b.timeMs - a.timeMs || b.meta.id.localeCompare(a.meta.id)
  );
}

/** Parse a saved library, dropping anything that does not look like an entry. */
export function parseLibrary(text: string): Library {
  let raw: unknown;
  try {
    raw = JSON.parse(text);
  } catch {
    return {};
  }
  if (!raw || typeof raw !== 'object') return {};
  const entries = (raw as { entries?: unknown }).entries;
  if (!entries || typeof entries !== 'object') return {};
  const lib: Library = {};
  for (const e of Object.values(entries as Record<string, unknown>)) {
    if (!e || typeof e !== 'object') continue;
    const x = e as LibraryEntry;
    if (typeof x.key !== 'string' || !x.meta || typeof x.meta.id !== 'string') continue;
    if (typeof x.meta.bytes !== 'number' || x.key !== clipKey(x.meta)) continue;
    lib[x.key] = {
      key: x.key,
      meta: x.meta,
      onHat: !!x.onHat,
      local: !!x.local,
      timeMs: typeof x.timeMs === 'number' ? x.timeMs : 0,
      timeSource: x.timeSource === 'hat' ? 'hat' : 'before',
      firstSeenMs: typeof x.firstSeenMs === 'number' ? x.firstSeenMs : 0,
    };
  }
  return lib;
}

export function serializeLibrary(lib: Library): string {
  return JSON.stringify({ version: 1, entries: lib });
}
