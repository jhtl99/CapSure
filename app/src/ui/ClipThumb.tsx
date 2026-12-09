import { useEffect, useRef, useState } from 'react';
import { StyleSheet, Text, View, ViewStyle } from 'react-native';
import { Image } from 'expo-image';

import type { DeviceClient } from '../device/client';
import { useConnection } from '../store/AppStore';
import { thumbUri } from '../device/thumbs';
import type { ClipMeta } from '../device/types';
import { formatDuration } from './theme';
import { themedStyles } from './ThemeProvider';

/**
 * A clip's first frame, with the duration sitting on the picture.
 * Comes from the device's `/thumb` endpoint through the client's queue, so
 * this works before the clip has been downloaded, and is kept on the phone
 * afterwards.
 */
export function ClipThumb({
  client,
  meta,
  durationMs,
  style,
}: {
  client: DeviceClient;
  meta: Pick<ClipMeta, 'id' | 'bytes'>;
  durationMs?: number;
  style?: ViewStyle;
}) {
  const styles = useStyles();
  const [uri, setUri] = useState<string | null>(null);
  const [failed, setFailed] = useState(false);
  // Bumps on every (re)connection, so a thumbnail that could not load with
  // the hat away gets one more try when it is back. A loaded one is left alone.
  const { session } = useConnection();
  const key = `${meta.id}_${meta.bytes}`;
  const loaded = useRef<string | null>(null);

  useEffect(() => {
    if (loaded.current === key) return;
    let cancelled = false;
    setUri(null);
    setFailed(false);
    thumbUri(client, meta)
      .then((u) => {
        if (cancelled) return;
        loaded.current = key;
        setUri(u);
      })
      .catch(() => {
        if (!cancelled) setFailed(true);
      });
    return () => {
      cancelled = true;
    };
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [client, key, session]);

  return (
    <View style={[styles.frame, style]}>
      {failed || !uri ? (
        <View style={[StyleSheet.absoluteFill, styles.fallback]} />
      ) : (
        <Image
          source={{ uri }}
          style={StyleSheet.absoluteFill}
          contentFit="cover"
          cachePolicy="memory"
          transition={150}
          onError={() => setFailed(true)}
        />
      )}
      {durationMs != null ? (
        <View style={styles.badge}>
          <Text style={styles.badgeText}>{formatDuration(durationMs)}</Text>
        </View>
      ) : null}
    </View>
  );
}

const useStyles = themedStyles((colors) => StyleSheet.create({
  frame: {
    backgroundColor: '#000',
    overflow: 'hidden',
    borderRadius: 8,
  },
  fallback: { backgroundColor: colors.surfaceAlt },
  badge: {
    position: 'absolute',
    right: 4,
    bottom: 4,
    backgroundColor: 'rgba(0,0,0,0.72)',
    borderRadius: 4,
    paddingHorizontal: 5,
    paddingVertical: 1,
  },
  badgeText: { color: '#fff', fontSize: 11, fontVariant: ['tabular-nums'] },
}));
