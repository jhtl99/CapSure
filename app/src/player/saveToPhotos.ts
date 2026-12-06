/**
 * Put a downloaded clip in the iPhone's Photos library.
 *
 * A .cap is turned into a QuickTime .mov first (see mov.ts: no re-encoding),
 * written to the cache, handed to Photos, then deleted; Photos keeps its own
 * copy. Clips from the mock are .mov already and go straight in.
 */

import { Directory, File, Paths } from 'expo-file-system';
import * as MediaLibrary from 'expo-media-library/legacy';

import { indexClip } from '../device/clip';
import { localClipFile } from '../device/download';
import type { LibraryEntry } from '../store/library';
import { buildMov } from './mov';

export class PhotosPermissionError extends Error {
  constructor() {
    super('CapSure is not allowed to add to Photos. Allow it in Settings › Expo Go › Photos.');
    this.name = 'PhotosPermissionError';
  }
}

export async function saveToPhotos(entry: LibraryEntry): Promise<void> {
  // Write-only access ("Add Photos Only") is all this needs.
  let perm = await MediaLibrary.getPermissionsAsync(true);
  if (!perm.granted && perm.canAskAgain) perm = await MediaLibrary.requestPermissionsAsync(true);
  if (!perm.granted) throw new PhotosPermissionError();

  const src = localClipFile(entry.meta);
  if (!src.exists) throw new Error('This clip is not on the phone any more. Download it again.');

  if (entry.meta.format === 'mov') {
    await MediaLibrary.saveToLibraryAsync(src.uri);
    return;
  }

  const dir = new Directory(Paths.cache, 'exports');
  if (!dir.exists) dir.create({ intermediates: true });
  const out = new File(dir, `CapSure_${entry.key}.mov`);
  try {
    const bytes = await src.bytes();
    const mov = buildMov(bytes, indexClip(bytes));
    if (out.exists) out.delete();
    out.create();
    out.writeSync(mov.bytes);
    try {
      await MediaLibrary.saveToLibraryAsync(out.uri);
    } catch (e) {
      // iOS refuses videos it cannot play back.
      throw new Error(
        `Photos would not accept the video${e instanceof Error ? ` (${e.message})` : ''}. ` +
          'Use caps2mp4.py on a laptop for this clip.'
      );
    }
  } finally {
    if (out.exists) out.delete();
  }
}
