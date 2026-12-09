import { afterEach, expect, it, vi } from 'vitest';
import { DeviceApiError, DeviceClient, DeviceUnreachableError } from '../client';
import { transferRemaining } from '../transfer';
import { describeDownloadError } from '../../ui/messages';

afterEach(() => vi.unstubAllGlobals());

it('reports a corrupt clip without range retries or classifying it as disconnected', async () => {
  const reason = 'Segment 16679: expected 1752324 bytes, found 229376.';
  const fetch = vi.fn(async () => new Response(JSON.stringify({ error: 'clip_corrupt', message: reason }), {
    status: 422, headers: { 'Content-Type': 'application/json' },
  }));
  vi.stubGlobal('fetch', fetch);
  const client = new DeviceClient({ baseUrl: 'http://192.168.4.1' });
  const append = vi.fn();
  const sleep = vi.fn(async () => {});
  let failure: unknown;
  try {
    await transferRemaining(100, 0, {
      fetchRange: (start, end) => client.getClipRange('0022', start, end, 100), append, sleep,
    });
  } catch (e) { failure = e; }
  expect(failure).toBeInstanceOf(DeviceApiError);
  expect(failure).not.toBeInstanceOf(DeviceUnreachableError);
  expect(describeDownloadError(failure, 0)).toContain(reason);
  expect(fetch).toHaveBeenCalledTimes(1);
  expect(append).not.toHaveBeenCalled();
  expect(sleep).not.toHaveBeenCalled();
  // A new manual attempt still reaches the device.
  await expect(client.getClipRange('0022', 0, 99, 100)).rejects.toMatchObject({ code: 'clip_corrupt' });
  expect(fetch).toHaveBeenCalledTimes(2);
});
