/**
 * The app's long-lived state: the connection, the clip library and the
 * download queue. Created once, above every screen, so nothing is lost or
 * duplicated when screens come and go.
 */

import { createContext, ReactNode, useContext, useEffect, useState, useSyncExternalStore } from 'react';
import { AppState } from 'react-native';

import { ConnectionManager } from './connection';
import { DownloadQueue } from './downloads';
import type { Observable } from './emitter';
import { LibraryStore } from './libraryStore';

export interface Stores {
  connection: ConnectionManager;
  library: LibraryStore;
  downloads: DownloadQueue;
}

function createStores(): Stores {
  const library = new LibraryStore();
  const connection = new ConnectionManager((clips) => library.applyListing(clips));
  const downloads = new DownloadQueue(library, connection);
  return { connection, library, downloads };
}

const Ctx = createContext<Stores | null>(null);

export function AppStoreProvider({ children }: { children: ReactNode }) {
  const [stores] = useState(createStores);

  useEffect(() => {
    stores.connection.start();
    // Coming back from Wi-Fi settings (or the lock screen): look right away.
    const sub = AppState.addEventListener('change', (s) => {
      if (s === 'active') stores.connection.kick();
    });
    return () => {
      sub.remove();
      stores.connection.stop();
    };
  }, [stores]);

  return <Ctx.Provider value={stores}>{children}</Ctx.Provider>;
}

export function useStores(): Stores {
  const s = useContext(Ctx);
  if (!s) throw new Error('useStores outside AppStoreProvider');
  return s;
}

function useObservable<T>(o: Observable<T>): T {
  return useSyncExternalStore(o.subscribe, o.get, o.get);
}

export const useConnection = () => useObservable(useStores().connection.state);
export const useLibrary = () => useObservable(useStores().library.state);
export const useDownloads = () => useObservable(useStores().downloads.state);
