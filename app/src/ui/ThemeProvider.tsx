import { createContext, useContext, useState } from 'react';
import type { ReactNode } from 'react';
import { File, Paths } from 'expo-file-system';

import { palettes, typography } from './theme';
import type { Palette, ThemeMode } from './theme';

const themes = {
  dark: { colors: palettes.dark, type: typography(palettes.dark) },
  light: { colors: palettes.light, type: typography(palettes.light) },
};

const ThemeContext = createContext({ mode: 'dark' as ThemeMode, setMode: (_mode: ThemeMode) => {} });

function savedMode(): ThemeMode {
  try {
    const file = new File(Paths.document, 'capsure-theme.txt');
    if (file.exists && file.textSync() === 'light') return 'light';
  } catch {
    // The app can still use the default appearance.
  }
  return 'dark';
}

export function ThemeProvider({ children }: { children: ReactNode }) {
  const [mode, updateMode] = useState(savedMode);

  function setMode(next: ThemeMode) {
    updateMode(next);
    try {
      const file = new File(Paths.document, 'capsure-theme.txt');
      if (!file.exists) file.create();
      file.write(next);
    } catch {
      // Keep the selected appearance for this session if storage is unavailable.
    }
  }

  return <ThemeContext.Provider value={{ mode, setMode }}>{children}</ThemeContext.Provider>;
}

export function useTheme() {
  const selection = useContext(ThemeContext);
  return { ...selection, ...themes[selection.mode] };
}

export function themedStyles<T>(makeStyles: (colors: Palette) => T) {
  const styles = {
    dark: makeStyles(palettes.dark),
    light: makeStyles(palettes.light),
  };
  return function useStyles() {
    return styles[useContext(ThemeContext).mode];
  };
}
