import { existsSync, readFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import { describe, expect, it } from 'vitest';

import { indexClip } from '../device/clip';
import { buildMov } from './mov';

const CAP = fileURLToPath(new URL('../../../mock-device/clips/0001.cap', import.meta.url));

/** Box path -> [offset, size], first occurrence only (the video track comes first). */
function boxes(b: Uint8Array, start: number, end: number, path = ''): Record<string, [number, number]> {
  const dv = new DataView(b.buffer, b.byteOffset);
  const out: Record<string, [number, number]> = {};
  let at = start;
  while (at + 8 <= end) {
    const size = dv.getUint32(at);
    if (size < 8) throw new Error(`bad box size ${size} at ${at}`);
    const type = String.fromCharCode(...b.subarray(at + 4, at + 8));
    const p = path ? `${path}/${type}` : type;
    if (!out[p]) out[p] = [at, size];
    if (['moov', 'trak', 'mdia', 'minf', 'stbl', 'dinf', 'edts'].includes(type)) {
      for (const [k, v] of Object.entries(boxes(b, at + 8, at + size, p))) if (!out[k]) out[k] = v;
    }
    at += size;
  }
  expect(at).toBe(end);
  return out;
}

describe.runIf(existsSync(CAP))('buildMov', () => {
  it('writes a well-formed movie whose frame offsets point at JPEGs', () => {
    const cap = new Uint8Array(readFileSync(CAP));
    const idx = indexClip(cap);
    const mov = buildMov(cap, idx);
    const tree = boxes(mov.bytes, 0, mov.bytes.byteLength);
    expect(Object.keys(tree)).toEqual(expect.arrayContaining(['ftyp', 'mdat', 'moov/mvhd', 'moov/trak/mdia/minf/stbl/stsd']));

    const dv = new DataView(mov.bytes.buffer);
    const [stco] = tree['moov/trak/mdia/minf/stbl/stco'];
    const n = dv.getUint32(stco + 12);
    expect(n).toBe(idx.video.length);
    for (let i = 0; i < n; i++) {
      const o = dv.getUint32(stco + 16 + 4 * i);
      expect([mov.bytes[o], mov.bytes[o + 1]]).toEqual([0xff, 0xd8]);
    }
    expect(mov.frames).toBe(idx.video.length);
    expect(Math.abs(mov.durationMs - idx.durationUs / 1000)).toBeLessThan(150);
  });
});
