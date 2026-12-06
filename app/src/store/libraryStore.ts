/**
 * The library on disk, plus what the phone can check for itself (which clips
 * are really downloaded). One instance for the app; screens read it through
 * the hooks in AppStore.tsx.
 */

import { File, Paths } from 'expo-file-system';

import {
  adoptLegacyFile,
  clipsDirectory,
  deleteLocalClip,
  isDownloaded,
} from '../device/download';
import { deleteThumb } from '../device/thumbs';
import { clearPrepared } from '../player/prepare';
import type { ClipMeta } from '../device/types';
import { Observable } from './emitter';
import {
  Library,
  LibraryEntry,
  mergeListing,
  parseLibrary,
  serializeLibrary,
} from './library';

function libraryFile(): File {
  clipsDirectory(); // makes sure the folder exists
  return new File(Paths.document, 'clips', 'library.json');
}

export class LibraryStore {
  readonly state = new Observable<Library>({});

  constructor() {
    try {
      const f = libraryFile();
      if (f.exists) this.state.set(this.verify(parseLibrary(f.textSync())));
    } catch {
      /* a corrupt index costs us times for clips no longer on the hat, nothing more */
    }
  }

  get(key: string): LibraryEntry | undefined {
    return this.state.get()[key];
  }

  /** Fold in the hat's listing. */
  applyListing(listing: ClipMeta[]): void {
    this.commit(this.verify(mergeListing(this.state.get(), listing, Date.now())));
  }

  markLocal(key: string): void {
    const e = this.get(key);
    if (!e || e.local) return;
    this.commit({ ...this.state.get(), [key]: { ...e, local: true } });
  }

  /** Delete the phone's copy. A clip that is not on the hat either is gone. */
  removeLocal(key: string): void {
    const e = this.get(key);
    if (!e) return;
    deleteLocalClip(e.meta);
    clearPrepared(key);
    const next = { ...this.state.get() };
    if (e.onHat) next[key] = { ...e, local: false };
    else {
      delete next[key];
      deleteThumb(e.meta);
    }
    this.commit(next);
  }

  /**
   * Delete every clip file on the phone. Clips still on the hat stay listed
   * (and can be downloaded again); the rest are gone.
   */
  removeAllLocal(): number {
    const next: Library = {};
    let removed = 0;
    for (const [key, e] of Object.entries(this.state.get())) {
      if (e.local) {
        deleteLocalClip(e.meta);
        clearPrepared(key);
        removed++;
      }
      if (e.onHat) next[key] = e.local ? { ...e, local: false } : e;
      else deleteThumb(e.meta);
    }
    this.commit(next);
    return removed;
  }

  /** After the hat confirmed a delete. */
  markOffHat(key: string): void {
    const e = this.get(key);
    if (!e) return;
    const next = { ...this.state.get() };
    if (e.local) next[key] = { ...e, onHat: false };
    else delete next[key];
    this.commit(next);
  }

  /**
   * `local` is a promise about the phone's disk, so check it against the disk:
   * a file can vanish (phone storage cleanup, a reinstall that kept the index)
   * or be there from before the library existed.
   */
  private verify(lib: Library): Library {
    let changed = false;
    const next: Library = {};
    for (const [key, e] of Object.entries(lib)) {
      let local = isDownloaded(e.meta);
      if (!local && !e.local) local = adoptLegacyFile(e.meta);
      if (local !== e.local) changed = true;
      if (!local && !e.onHat) {
        changed = true;
        continue;
      }
      next[key] = local === e.local ? e : { ...e, local };
    }
    return changed ? next : lib;
  }

  private commit(next: Library): void {
    this.state.set(next);
    try {
      const f = libraryFile();
      if (!f.exists) f.create();
      f.writeSync(serializeLibrary(next));
    } catch {
      /* not fatal: the next change tries again */
    }
  }
}
