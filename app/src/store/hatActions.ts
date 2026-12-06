/**
 * Bulk actions on the hat's SD card. They go clip by clip through the normal
 * DELETE endpoint, which frees each clip's footage the same way a single
 * delete does; there is no firmware "wipe" to get wrong.
 */

import type { Stores } from './AppStore';

export interface WipeResult {
  deleted: number;
  failed: number;
}

export async function deleteAllFromHat(
  { connection, library, downloads }: Stores,
  onProgress: (done: number, total: number) => void
): Promise<WipeResult> {
  // Nothing new should start on a clip we are about to delete.
  downloads.cancelQueued();
  const client = connection.client;
  // Ask the hat, not the library: a clip saved seconds ago may not be listed yet.
  const clips = await client.listClips();
  let deleted = 0;
  let failed = 0;
  onProgress(0, clips.length);
  for (const c of clips) {
    try {
      await client.deleteClip(c.id);
      library.markOffHat(`${c.id}_${c.bytes}`);
      deleted++;
    } catch {
      failed++;
    }
    onProgress(deleted + failed, clips.length);
  }
  await connection.refreshList().catch(() => undefined);
  return { deleted, failed };
}
