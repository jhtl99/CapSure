import { describe, expect, it } from 'vitest';

import type { ClipMeta } from '../../device/types';
import { clipKey, Library, mergeListing, parseLibrary, serializeLibrary, sortedEntries } from '../library';

function clip(id: string, created: number, bytes = 1000): ClipMeta {
  return {
    id, created_unix_ms: created, duration_ms: 60000, bytes, width: 1280, height: 720,
    fps: 24, audio_sample_rate: 16000, acked: false, complete: true,
  };
}

describe('mergeListing', () => {
  it('adds new clips from the hat with the hat time', () => {
    const lib = mergeListing({}, [clip('0001', 5000)], 9000);
    const e = lib[clipKey(clip('0001', 5000))];
    expect(e).toMatchObject({ onHat: true, local: false, timeMs: 5000, timeSource: 'hat', firstSeenMs: 9000 });
  });

  it('marks a clip with no time as "before" first sight', () => {
    const lib = mergeListing({}, [clip('0001', 0)], 9000);
    expect(Object.values(lib)[0]).toMatchObject({ timeMs: 9000, timeSource: 'before' });
  });

  it('upgrades to the hat time once the hat learns it', () => {
    let lib = mergeListing({}, [clip('0001', 0)], 9000);
    lib = mergeListing(lib, [clip('0001', 4000)], 12000);
    expect(Object.values(lib)[0]).toMatchObject({ timeMs: 4000, timeSource: 'hat', firstSeenMs: 9000 });
  });

  it('keeps a known time when the hat forgets it (rebooted)', () => {
    let lib = mergeListing({}, [clip('0001', 4000)], 9000);
    lib = mergeListing(lib, [clip('0001', 0)], 12000);
    expect(Object.values(lib)[0]).toMatchObject({ timeMs: 4000, timeSource: 'hat' });
  });

  it('keeps downloaded clips that left the hat and drops the rest', () => {
    let lib = mergeListing({}, [clip('0001', 1), clip('0002', 2)], 9);
    const k1 = clipKey(clip('0001', 1));
    lib = { ...lib, [k1]: { ...lib[k1], local: true } };
    lib = mergeListing(lib, [], 10);
    expect(Object.keys(lib)).toEqual([k1]);
    expect(lib[k1].onHat).toBe(false);
  });

  it('treats a reused id with a different size as a different clip', () => {
    let lib = mergeListing({}, [clip('0001', 1, 1000)], 9);
    const old = clipKey(clip('0001', 1, 1000));
    lib = { ...lib, [old]: { ...lib[old], local: true } };
    lib = mergeListing(lib, [clip('0001', 50, 2000)], 60);
    expect(Object.keys(lib).sort()).toEqual(['0001_1000', '0001_2000']);
    expect(lib['0001_2000'].local).toBe(false);
    expect(lib['0001_1000']).toMatchObject({ local: true, onHat: false, timeMs: 1 });
  });
});

describe('persistence', () => {
  it('round-trips and rejects junk', () => {
    const lib: Library = mergeListing({}, [clip('0003', 7)], 8);
    expect(parseLibrary(serializeLibrary(lib))).toEqual(lib);
    expect(parseLibrary('not json')).toEqual({});
    expect(parseLibrary('{"entries":{"x":{"key":"../evil","meta":{"id":"x","bytes":1}}}}')).toEqual({});
  });
});

it('sorts newest first', () => {
  const lib = mergeListing({}, [clip('0001', 1), clip('0002', 3), clip('0003', 2)], 9);
  expect(sortedEntries(lib).map((e) => e.meta.id)).toEqual(['0002', '0003', '0001']);
});
