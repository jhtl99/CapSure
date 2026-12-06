/**
 * Every clip download in the app goes through this one queue.
 *
 * It lives outside the screens, so opening a clip or switching tabs never
 * orphans a download or starts a second one on the same file. One clip at a
 * time: the hat serves one client, and its recorder already drops frames while
 * a transfer runs, so overlapping clips would only make both slower.
 *
 * A download that stopped because the hat went out of reach is picked up again
 * automatically the next time the hat connects.
 */

import { DeviceUnreachableError } from '../device/client';
import { isDownloaded, partialFraction, pullClip } from '../device/download';
import { describeDownloadError } from '../ui/messages';
import type { ConnectionManager } from './connection';
import { Observable } from './emitter';
import type { LibraryStore } from './libraryStore';

export interface DownloadJob {
  key: string;
  state: 'queued' | 'active' | 'failed';
  fraction: number;
  error?: string;
  /** Stopped only because the hat was unreachable; retried on reconnect. */
  retryOnConnect?: boolean;
}

export type DownloadsState = Record<string, DownloadJob>;

export class DownloadQueue {
  readonly state = new Observable<DownloadsState>({});
  private order: string[] = [];
  private running = false;

  constructor(
    private readonly library: LibraryStore,
    private readonly connection: ConnectionManager
  ) {
    let session = connection.state.get().session;
    connection.state.subscribe(() => {
      const s = connection.state.get();
      if (s.phase === 'connected' && s.session !== session) {
        session = s.session;
        this.resumeAfterReconnect();
      }
    });
  }

  /** Queue a clip. Re-queues a failed one; ignores one already queued or running. */
  enqueue(key: string): void {
    const e = this.library.get(key);
    if (!e || e.local) return;
    const job = this.state.get()[key];
    if (job && job.state !== 'failed') return;
    this.order.push(key);
    this.setJob(key, { key, state: 'queued', fraction: partialFraction(e.meta) });
    void this.run();
  }

  enqueueAll(keys: string[]): void {
    keys.forEach((k) => this.enqueue(k));
  }

  /**
   * Drop everything waiting, including downloads parked until the hat comes
   * back. The clip in progress finishes; its partial file is kept either way.
   */
  cancelQueued(): void {
    this.order = [];
    this.state.update((s) => {
      const next: DownloadsState = {};
      for (const [k, j] of Object.entries(s)) {
        if (j.state === 'queued' || (j.state === 'failed' && j.retryOnConnect)) continue;
        next[k] = j;
      }
      return next;
    });
  }

  get pending(): number {
    return Object.values(this.state.get()).filter((j) => j.state !== 'failed').length;
  }

  // ---------------------------------------------------------------------

  private setJob(key: string, job: DownloadJob | null): void {
    this.state.update((s) => {
      const next = { ...s };
      if (job) next[key] = job;
      else delete next[key];
      return next;
    });
  }

  private resumeAfterReconnect(): void {
    for (const j of Object.values(this.state.get())) {
      if (j.state === 'failed' && j.retryOnConnect) this.enqueue(j.key);
    }
  }

  private async run(): Promise<void> {
    if (this.running) return;
    this.running = true;
    try {
      while (this.order.length) {
        const key = this.order.shift()!;
        const job = this.state.get()[key];
        const entry = this.library.get(key);
        if (!job || job.state !== 'queued') continue;
        if (!entry || entry.local) {
          this.setJob(key, null);
          continue;
        }
        if (!entry.onHat) {
          this.setJob(key, { ...job, state: 'failed', error: 'This clip is no longer on the hat.' });
          continue;
        }

        let fraction = job.fraction;
        this.setJob(key, { key, state: 'active', fraction });
        try {
          await pullClip(this.connection.client, entry.meta, (p) => {
            fraction = p.fraction;
            this.setJob(key, { key, state: 'active', fraction });
          });
          this.library.markLocal(key);
          this.setJob(key, null);
        } catch (e) {
          if (isDownloaded(entry.meta)) {
            // Verified on the phone; only the ack failed. The hat keeps its
            // copy a while longer, which is harmless.
            this.library.markLocal(key);
            this.setJob(key, null);
            continue;
          }
          const unreachable = e instanceof DeviceUnreachableError;
          this.setJob(key, {
            key,
            state: 'failed',
            fraction,
            error: describeDownloadError(e, fraction),
            retryOnConnect: unreachable,
          });
          if (unreachable) {
            // Everything behind it would fail the same way. Park them too.
            for (const k of this.order.splice(0)) {
              const j = this.state.get()[k];
              if (j) this.setJob(k, { ...j, state: 'failed', retryOnConnect: true, error: 'Waiting for the hat.' });
            }
            this.connection.kick();
          }
        }
      }
    } finally {
      this.running = false;
    }
  }
}
