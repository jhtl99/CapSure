/**
 * The one place that talks to the hat about whether it is there.
 *
 *   searching  no hat yet; tries every few seconds (and whenever the app comes
 *              back to the front, e.g. from Wi-Fi settings)
 *   connected  answering; status is polled, the clip list refreshed
 *   lost       was connected, stopped answering; keeps trying, and the clips
 *              on the phone stay usable meanwhile
 *   off        the user pressed Disconnect; nothing runs until Connect
 *
 * Every (re)connection sends the phone's clock first: the hat has no RTC, and
 * after a reboot it has forgotten the time.
 *
 * No React or React Native in here; the app wires AppState to `kick()`.
 */

import {
  AUTO_CONNECT_MS,
  CONNECT_TIMEOUT_MS,
  DEFAULT_BASE_URL,
  REQUEST_TIMEOUT_MS,
  STATUS_MISSES_BEFORE_LOST,
  STATUS_POLL_MS,
} from '../config';
import { DeviceClient } from '../device/client';
import type { ClipMeta, DeviceStatus } from '../device/types';
import { normalizeBaseUrl } from '../device/validate';
import { Observable } from './emitter';

export type Phase = 'searching' | 'connected' | 'lost' | 'off';

export interface ConnectionState {
  phase: Phase;
  baseUrl: string;
  /** Always set, so cached thumbnails resolve with the hat off. */
  client: DeviceClient;
  /** Last reading; kept through `lost` so Settings has something to show. */
  status: DeviceStatus | null;
  /** Attempts since the last connection, for "checked N times". */
  tries: number;
  /** Bumped on each new connection (not on each poll). */
  session: number;
  /** Last failed clip list refresh, cleared by the next good one. */
  listError: unknown;
}

/** Every this many status polls, also fetch the clip list, so new presses show up. */
const LIST_EVERY_POLLS = 2;

/** A quiet background attempt gives up sooner than a tap on "Connect now". */
const QUIET_TIMEOUT_MS = 2500;

function makeClient(baseUrl: string): DeviceClient {
  return new DeviceClient({ baseUrl, timeoutMs: REQUEST_TIMEOUT_MS });
}

export class ConnectionManager {
  readonly state: Observable<ConnectionState>;
  private timer: ReturnType<typeof setTimeout> | null = null;
  private busy = false;
  private misses = 0;
  private polls = 0;

  constructor(
    private readonly onListing: (clips: ClipMeta[]) => void,
    baseUrl: string = DEFAULT_BASE_URL
  ) {
    this.state = new Observable<ConnectionState>({
      phase: 'searching',
      baseUrl,
      client: makeClient(baseUrl),
      status: null,
      tries: 0,
      session: 0,
      listError: null,
    });
  }

  get client(): DeviceClient {
    return this.state.get().client;
  }

  get connected(): boolean {
    return this.state.get().phase === 'connected';
  }

  start(): void {
    this.schedule(0);
  }

  stop(): void {
    if (this.timer) clearTimeout(this.timer);
    this.timer = null;
  }

  /** Something changed outside (app came to the front): check now. */
  kick(): void {
    if (this.state.get().phase === 'off') return;
    this.schedule(0);
  }

  /**
   * A tap on "Connect now". Throws what went wrong, for the screen to show;
   * either way the manager keeps looking in the background afterwards.
   */
  async connectNow(): Promise<void> {
    if (this.state.get().phase === 'off') this.patch({ phase: 'searching', tries: 0 });
    if (this.connected) return;
    try {
      await this.attempt(CONNECT_TIMEOUT_MS, true);
    } finally {
      // After Disconnect the loop is stopped. Restart it either way: polling
      // if this worked, background retries if it did not.
      if (!this.timer) this.schedule(this.connected ? STATUS_POLL_MS : AUTO_CONNECT_MS);
    }
  }

  disconnect(): void {
    this.stop();
    this.patch({ phase: 'off', tries: 0 });
  }

  /** Point at another address (the mock, a laptop). Starts looking at once. */
  setBaseUrl(input: string): void {
    const baseUrl = normalizeBaseUrl(input); // throws InvalidAddressError for the screen
    this.stop();
    this.patch({ baseUrl, client: makeClient(baseUrl), phase: 'searching', status: null, tries: 0 });
    this.schedule(0);
  }

  /** Pull-to-refresh. Throws so the screen can say why it failed. */
  async refreshList(): Promise<void> {
    if (!this.connected) await this.connectNow();
    else await this.fetchList();
  }

  // ---------------------------------------------------------------------

  private patch(p: Partial<ConnectionState>): void {
    this.state.update((s) => ({ ...s, ...p }));
  }

  private schedule(ms: number): void {
    if (this.timer) clearTimeout(this.timer);
    this.timer = setTimeout(() => {
      this.timer = null;
      void this.tick();
    }, ms);
  }

  private async tick(): Promise<void> {
    const { phase } = this.state.get();
    if (phase === 'off') return;
    if (phase === 'connected') await this.poll();
    else await this.attempt(QUIET_TIMEOUT_MS, false).catch(() => undefined);
    if (this.state.get().phase === 'off') return;
    this.schedule(this.connected ? STATUS_POLL_MS : AUTO_CONNECT_MS);
  }

  /** Reach the hat, set its clock, fetch its clips. */
  private async attempt(timeoutMs: number, loud: boolean): Promise<void> {
    if (this.busy) {
      if (!loud) return;
      while (this.busy) await new Promise((r) => setTimeout(r, 100));
      if (this.connected) return;
    }
    this.busy = true;
    const client = this.client;
    try {
      await client.getStatus({ timeoutMs });
      const status = await client.setTime(Date.now());
      if (client !== this.client || this.state.get().phase === 'off') return; // superseded
      this.misses = 0;
      this.polls = 0;
      const s = this.state.get();
      this.patch({ phase: 'connected', status, tries: 0, session: s.session + 1 });
      await this.fetchList().catch(() => undefined);
    } catch (e) {
      if (client === this.client) this.patch({ tries: this.state.get().tries + 1 });
      throw e;
    } finally {
      this.busy = false;
    }
  }

  private async poll(): Promise<void> {
    const client = this.client;
    // A download already proves the link and holds the hat's attention.
    if (client.transferring || this.busy) return;
    this.busy = true;
    try {
      const status = await client.getStatus();
      if (client !== this.client) return;
      this.misses = 0;
      // A hat that rebooted has forgotten the time. Tell it again.
      const fixed = status.clock_set ? status : await client.setTime(Date.now());
      this.patch({ status: fixed });
      if (++this.polls % LIST_EVERY_POLLS === 0 && !client.transferring) {
        await this.fetchList().catch(() => undefined);
      }
    } catch {
      if (client !== this.client) return;
      if (++this.misses >= STATUS_MISSES_BEFORE_LOST) this.patch({ phase: 'lost', tries: 0 });
    } finally {
      this.busy = false;
    }
  }

  private async fetchList(): Promise<void> {
    const client = this.client;
    try {
      const clips = await client.listClips();
      if (client !== this.client) return;
      this.onListing(clips);
      if (this.state.get().listError) this.patch({ listError: null });
    } catch (e) {
      if (client === this.client) this.patch({ listError: e });
      throw e;
    }
  }
}
