/**
 * Clip thumbnails, fetched through the client's queue and kept with the clips.
 *
 * Letting <Image> load `/thumb` URLs directly would open one connection per
 * gallery row at once, and the device serves one client at a time. Here each
 * thumbnail is one queued request, made once per clip. They live in the
 * documents folder (not the cache, which iOS may empty) so downloaded clips
 * keep their pictures with the hat off.
 */

import { Directory, File, Paths } from 'expo-file-system';

import type { DeviceClient } from './client';
import type { ClipMeta } from './types';
import { assertClipId } from './validate';

const inflight = new Map<string, Promise<string>>();

export function thumbFile(meta: Pick<ClipMeta, 'id' | 'bytes'>): File {
  const dir = new Directory(Paths.document, 'thumbs');
  if (!dir.exists) dir.create({ intermediates: true });
  return new File(dir, `${assertClipId(meta.id)}_${meta.bytes}.jpg`);
}

/** file:// URI of the clip's first frame, downloading it if needed. */
export function thumbUri(client: DeviceClient, meta: Pick<ClipMeta, 'id' | 'bytes'>): Promise<string> {
  const file = thumbFile(meta);
  if (file.exists && file.size > 0) return Promise.resolve(file.uri);

  const key = file.uri;
  let pending = inflight.get(key);
  if (!pending) {
    pending = client
      .getThumb(meta.id)
      .then((bytes) => {
        if (bytes[0] !== 0xff || bytes[1] !== 0xd8) throw new Error('thumbnail is not a JPEG');
        if (file.exists) file.delete();
        file.create();
        file.writeSync(bytes);
        return file.uri;
      })
      .finally(() => inflight.delete(key));
    inflight.set(key, pending);
  }
  return pending;
}

export function deleteThumb(meta: Pick<ClipMeta, 'id' | 'bytes'>): void {
  const f = thumbFile(meta);
  if (f.exists) f.delete();
}
