import { useEffect, useRef, useState } from 'react';
import { Alert, Text, View } from 'react-native';
import { getTotalDiskCapacityAsync } from 'expo-file-system/legacy';

import { clearAllPrepared, preparedCacheBytes } from '../player/prepare';
import { useDownloads, useLibrary, useStores } from '../store/AppStore';
import { Button, Card, Row } from './components';
import { formatBytes, space } from './theme';
import { useTheme } from './ThemeProvider';

/**
 * What CapSure keeps on this phone, and the buttons to clear it. Works with
 * the hat off: nothing here talks to the hat.
 */
export function PhoneStorageCard({ visible }: { visible: boolean }) {
  const { type } = useTheme();
  const { library, downloads } = useStores();
  const lib = useLibrary();
  const jobs = useDownloads();
  const [cacheBytes, setCacheBytes] = useState(0);
  const [capacity, setCapacity] = useState<number | null>(null);
  const cacheMeasurement = useRef(0);
  const [note, setNote] = useState<string | null>(null);

  const entries = Object.values(lib);
  const local = entries.filter((e) => e.local);
  const clipBytes = local.reduce((n, e) => n + e.meta.bytes, 0);
  const onlyHere = local.filter((e) => !e.onHat).length;
  const downloading = Object.values(jobs).some((j) => j.state === 'active');

  useEffect(() => {
    if (!visible) return;

    let cancelled = false;
    void getTotalDiskCapacityAsync().then(
      (bytes) => {
        if (!cancelled) setCapacity(Number.isFinite(bytes) && bytes > 0 ? bytes : null);
      },
      () => {
        if (!cancelled) setCapacity(null);
      }
    );
    return () => { cancelled = true; };
  }, [visible]);

  // Measuring walks the unpacked frame files. Refresh off the JS thread when
  // Settings is visible, including after returning from playback.
  useEffect(() => {
    if (!visible) return;

    const measurement = ++cacheMeasurement.current;
    void preparedCacheBytes().then(
      (bytes) => {
        if (cacheMeasurement.current === measurement) setCacheBytes(bytes);
      },
      () => {
        if (cacheMeasurement.current === measurement) setCacheBytes(0);
      }
    );
    return () => { cacheMeasurement.current++; };
  }, [lib, visible]);

  function clearCache() {
    cacheMeasurement.current++;
    clearAllPrepared();
    setCacheBytes(0);
    setNote('Playback cache cleared. Clips unpack again the next time you open them.');
  }

  function removeAll() {
    if (downloading) {
      Alert.alert('A download is running', 'Wait for it to finish, then try again.');
      return;
    }
    const warn =
      onlyHere === 0
        ? 'Every one of them is still on the hat, so you can download them again.'
        : `${onlyHere} ${onlyHere === 1 ? 'is' : 'are'} no longer on the hat and will be gone for good.`;
    Alert.alert(`Remove ${local.length} ${local.length === 1 ? 'clip' : 'clips'} from this phone?`, warn, [
      { text: 'Cancel', style: 'cancel' },
      {
        text: 'Remove all',
        style: 'destructive',
        onPress: () => {
          downloads.cancelQueued();
          const n = library.removeAllLocal();
          cacheMeasurement.current++;
          clearAllPrepared();
          setCacheBytes(0);
          setNote(`Removed ${n} ${n === 1 ? 'clip' : 'clips'} from this phone.`);
        },
      },
    ]);
  }

  return (
    <Card>
      <Text style={type.heading}>This phone</Text>
      <Row label="Clips downloaded" value={`${local.length} of ${entries.length}`} />
      <Row label="Clip files" value={formatBytes(clipBytes)} />
      <Row label="Playback cache" value={formatBytes(cacheBytes)} />
      <Row label="CapSure storage used" value={formatBytes(clipBytes + cacheBytes)} />
      <Row label="Phone capacity" value={capacity === null ? '—' : formatBytes(capacity)} />
      {note ? <Text style={type.dim}>{note}</Text> : null}
      <View style={{ gap: space.sm }}>
        <Button
          title="Clear playback cache"
          variant="secondary"
          onPress={clearCache}
          disabled={cacheBytes === 0}
        />
        <Button
          title="Remove all clips from this phone"
          variant="danger"
          onPress={removeAll}
          disabled={local.length === 0}
        />
      </View>
    </Card>
  );
}
