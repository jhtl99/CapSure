/**
 * Repackage a CAPS1 clip as a QuickTime .mov without re-encoding anything.
 *
 * A .cap is already JPEG frames plus 16-bit PCM, each with a timestamp, and
 * QuickTime has a codec for exactly each of those: 'jpeg' (Photo/Motion JPEG)
 * for video and 'sowt' (little-endian PCM) for audio. So the export is copying
 * bytes into an 'mdat' box and writing the tables that say where each frame
 * and audio block is and when it plays. A 60 s clip takes about as long as
 * copying 25 MB.
 *
 * Layout: ftyp, mdat (all video frames, then all audio), moov. Frame times
 * come straight from pts_us, so uneven frame spacing is kept as recorded.
 *
 * No React Native imports: this runs under vitest.
 */

import { ClipIndex, payloadOf } from '../device/clip';

/** Video media timescale: the usual 90 kHz, fine enough for any frame rate. */
const VIDEO_TS = 90000;
/** Movie timescale (track durations, edit lists). */
const MOVIE_TS = 1000;

// ---------------------------------------------------------------- writer
class Buf {
  private parts: Uint8Array[] = [];
  length = 0;
  private push(b: Uint8Array) {
    this.parts.push(b);
    this.length += b.byteLength;
  }
  u8(v: number) { this.push(Uint8Array.of(v & 0xff)); return this; }
  u16(v: number) { const b = new Uint8Array(2); new DataView(b.buffer).setUint16(0, v & 0xffff); this.push(b); return this; }
  u32(v: number) { const b = new Uint8Array(4); new DataView(b.buffer).setUint32(0, v >>> 0); this.push(b); return this; }
  i32(v: number) { const b = new Uint8Array(4); new DataView(b.buffer).setInt32(0, v | 0); this.push(b); return this; }
  str(s: string) { this.push(Uint8Array.from(s, (c) => c.charCodeAt(0))); return this; }
  zeros(n: number) { this.push(new Uint8Array(n)); return this; }
  bytes(b: Uint8Array) { this.push(b); return this; }
  done(): Uint8Array {
    const out = new Uint8Array(this.length);
    let at = 0;
    for (const p of this.parts) { out.set(p, at); at += p.byteLength; }
    return out;
  }
}

function box(type: string, ...children: Uint8Array[]): Uint8Array {
  const b = new Buf();
  const size = 8 + children.reduce((n, c) => n + c.byteLength, 0);
  b.u32(size).str(type);
  children.forEach((c) => b.bytes(c));
  return b.done();
}

/** version (8 bits) + flags (24 bits). */
function fullHeader(version: number, flags: number): Buf {
  return new Buf().u8(version).u8(flags >> 16).u8(flags >> 8).u8(flags);
}

const MATRIX = [0x00010000, 0, 0, 0, 0x00010000, 0, 0, 0, 0x40000000];
function matrix(b: Buf): Buf {
  MATRIX.forEach((v) => b.u32(v));
  return b;
}

// ---------------------------------------------------------------- boxes
function mvhd(durationMs: number, nextTrack: number): Uint8Array {
  const b = fullHeader(0, 0).u32(0).u32(0).u32(MOVIE_TS).u32(durationMs)
    .u32(0x00010000).u16(0x0100).zeros(10);
  matrix(b).zeros(24).u32(nextTrack);
  return box('mvhd', b.done());
}

function tkhd(id: number, durationMs: number, audio: boolean, w: number, h: number): Uint8Array {
  const b = fullHeader(0, 0x0f).u32(0).u32(0).u32(id).u32(0).u32(durationMs).zeros(8)
    .u16(0).u16(0).u16(audio ? 0x0100 : 0).u16(0);
  matrix(b).u32(audio ? 0 : w << 16).u32(audio ? 0 : h << 16);
  return box('tkhd', b.done());
}

/** Start the track `startMs` into the movie (an empty edit first, if any). */
function edts(startMs: number, durationMs: number): Uint8Array {
  const entries = startMs > 0 ? 2 : 1;
  const b = fullHeader(0, 0).u32(entries);
  if (startMs > 0) b.u32(startMs).i32(-1).u32(0x00010000);
  b.u32(durationMs).i32(0).u32(0x00010000);
  return box('edts', box('elst', b.done()));
}

function mdhd(timescale: number, duration: number): Uint8Array {
  return box('mdhd', fullHeader(0, 0).u32(0).u32(0).u32(timescale).u32(duration).u16(0x55c4).u16(0).done());
}

function hdlr(componentType: string, subtype: string, name: string): Uint8Array {
  return box('hdlr', fullHeader(0, 0).str(componentType).str(subtype).u32(0).u32(0).u32(0)
    .u8(name.length).str(name).done());
}

function dinf(): Uint8Array {
  const alis = box('alis', fullHeader(0, 1).done()); // flag 1: data is in this file
  return box('dinf', box('dref', fullHeader(0, 0).u32(1).bytes(alis).done()));
}

function stts(entries: [count: number, delta: number][]): Uint8Array {
  const b = fullHeader(0, 0).u32(entries.length);
  entries.forEach(([c, d]) => b.u32(c).u32(d));
  return box('stts', b.done());
}

function stsc(entries: [firstChunk: number, perChunk: number][]): Uint8Array {
  const b = fullHeader(0, 0).u32(entries.length);
  entries.forEach(([f, n]) => b.u32(f).u32(n).u32(1));
  return box('stsc', b.done());
}

function stsz(fixed: number, count: number, sizes?: number[]): Uint8Array {
  const b = fullHeader(0, 0).u32(fixed).u32(count);
  if (!fixed) sizes!.forEach((s) => b.u32(s));
  return box('stsz', b.done());
}

function stco(offsets: number[]): Uint8Array {
  const b = fullHeader(0, 0).u32(offsets.length);
  offsets.forEach((o) => b.u32(o));
  return box('stco', b.done());
}

function jpegEntry(w: number, h: number): Uint8Array {
  const name = 'Photo - JPEG';
  const b = new Buf().zeros(6).u16(1)           // reserved, data reference index
    .u16(0).u16(0).u32(0)                       // version, revision, vendor
    .u32(0).u32(512)                            // temporal, spatial quality
    .u16(w).u16(h).u32(0x00480000).u32(0x00480000)
    .u32(0).u16(1)                              // data size, frames per sample
    .u8(name.length).str(name).zeros(31 - name.length)
    .u16(24).u16(0xffff);                       // depth, no color table
  return box('jpeg', b.done());
}

function sowtEntry(channels: number, bits: number, rate: number): Uint8Array {
  const b = new Buf().zeros(6).u16(1)
    .u16(0).u16(0).u32(0)                       // version 0, revision, vendor
    .u16(channels).u16(bits).u16(0).u16(0)      // compression id, packet size
    .u32(rate * 65536);                         // 16.16 fixed point
  return box('sowt', b.done());
}

// ---------------------------------------------------------------- build
export interface MovInfo {
  bytes: Uint8Array;
  durationMs: number;
  frames: number;
}

/** Reject anything a QuickTime 'sowt' track could not describe. */
function audioUsable(index: ClipIndex): boolean {
  const h = index.header;
  return index.audio.length > 0 && h.audioBits === 16 && h.audioChannels >= 1 && h.audioSampleRate > 0 && h.audioSampleRate < 65536;
}

export function buildMov(clip: Uint8Array, index: ClipIndex): MovInfo {
  const { header } = index;
  const video = index.video;
  if (!video.length) throw new Error('This clip has no video frames to export.');
  const withAudio = audioUsable(index);
  const audio = withAudio ? index.audio : [];

  // --- media data --------------------------------------------------------
  const ftyp = box('ftyp', new Buf().str('qt  ').u32(0x00000200).str('qt  ').done());
  const mediaBytes =
    video.reduce((n, r) => n + r.length, 0) + audio.reduce((n, r) => n + r.length, 0);
  const mdatStart = ftyp.byteLength;
  let at = mdatStart + 8;
  const vOffsets = video.map((r) => { const o = at; at += r.length; return o; });
  const aOffsets = audio.map((r) => { const o = at; at += r.length; return o; });

  // --- video timing --------------------------------------------------------
  const t0 = video[0].ptsUs;
  const avgUs = video.length > 1 ? (video[video.length - 1].ptsUs - t0) / (video.length - 1) : 1e6 / Math.max(1, header.fps);
  const ticks = (us: number) => Math.round((us * VIDEO_TS) / 1e6);
  const deltas: number[] = [];
  for (let i = 0; i < video.length; i++) {
    const end = i + 1 < video.length ? video[i + 1].ptsUs : video[i].ptsUs + avgUs;
    deltas.push(Math.max(1, ticks(end - t0) - ticks(video[i].ptsUs - t0)));
  }
  const vStts: [number, number][] = [];
  for (const d of deltas) {
    const last = vStts[vStts.length - 1];
    if (last && last[1] === d) last[0]++;
    else vStts.push([1, d]);
  }
  const vMediaDur = deltas.reduce((a, b) => a + b, 0);
  const vDurMs = Math.round((vMediaDur * MOVIE_TS) / VIDEO_TS);
  const vStartMs = Math.round(t0 / 1000);

  const videoTrak = box(
    'trak',
    tkhd(1, vDurMs, false, header.width, header.height),
    edts(vStartMs, vDurMs),
    box(
      'mdia',
      mdhd(VIDEO_TS, vMediaDur),
      hdlr('mhlr', 'vide', 'VideoHandler'),
      box(
        'minf',
        box('vmhd', fullHeader(0, 1).u16(0x40).u16(0x8000).u16(0x8000).u16(0x8000).done()),
        hdlr('dhlr', 'alis', 'DataHandler'),
        dinf(),
        box(
          'stbl',
          box('stsd', fullHeader(0, 0).u32(1).bytes(jpegEntry(header.width, header.height)).done()),
          stts(vStts),
          stsc([[1, 1]]),
          stsz(0, video.length, video.map((r) => r.length)),
          stco(vOffsets)
        )
      )
    )
  );

  // --- audio -------------------------------------------------------------
  let audioTrak: Uint8Array | null = null;
  let aDurMs = 0;
  if (withAudio) {
    const frameBytes = (header.audioBits / 8) * header.audioChannels;
    const perChunk = audio.map((r) => Math.floor(r.length / frameBytes));
    const aSamples = perChunk.reduce((a, b) => a + b, 0);
    const aStsc: [number, number][] = [];
    perChunk.forEach((n, i) => {
      if (!aStsc.length || aStsc[aStsc.length - 1][1] !== n) aStsc.push([i + 1, n]);
    });
    aDurMs = Math.round((aSamples * MOVIE_TS) / header.audioSampleRate);
    audioTrak = box(
      'trak',
      tkhd(2, aDurMs, true, 0, 0),
      edts(Math.round(audio[0].ptsUs / 1000), aDurMs),
      box(
        'mdia',
        mdhd(header.audioSampleRate, aSamples),
        hdlr('mhlr', 'soun', 'SoundHandler'),
        box(
          'minf',
          box('smhd', fullHeader(0, 0).u16(0).u16(0).done()),
          hdlr('dhlr', 'alis', 'DataHandler'),
          dinf(),
          box(
            'stbl',
            box('stsd', fullHeader(0, 0).u32(1).bytes(sowtEntry(header.audioChannels, header.audioBits, header.audioSampleRate)).done()),
            stts([[aSamples, 1]]),
            stsc(aStsc),
            stsz(frameBytes, aSamples),
            stco(aOffsets)
          )
        )
      )
    );
  }

  const movieMs = Math.max(vStartMs + vDurMs, audioTrak ? Math.round(audio[0].ptsUs / 1000) + aDurMs : 0);
  const moov = box('moov', mvhd(movieMs, audioTrak ? 3 : 2), videoTrak, ...(audioTrak ? [audioTrak] : []));

  // --- assemble --------------------------------------------------------------
  const out = new Uint8Array(mdatStart + 8 + mediaBytes + moov.byteLength);
  out.set(ftyp, 0);
  const dv = new DataView(out.buffer);
  dv.setUint32(mdatStart, 8 + mediaBytes);
  out.set([0x6d, 0x64, 0x61, 0x74], mdatStart + 4); // 'mdat'
  video.forEach((r, i) => out.set(payloadOf(clip, r), vOffsets[i]));
  audio.forEach((r, i) => out.set(payloadOf(clip, r), aOffsets[i]));
  out.set(moov, mdatStart + 8 + mediaBytes);

  return { bytes: out, durationMs: movieMs, frames: video.length };
}
