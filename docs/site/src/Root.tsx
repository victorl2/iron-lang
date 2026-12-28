import type {ComponentType} from 'react';
import {Theme, type ThemeMode} from '@astryxdesign/core/theme';
import '@astryxdesign/core/reset.css';
import '@astryxdesign/core/astryx.css';
import {defaultThemeSlug, themeModes, themes} from './astryx-themes';
import './home.css';

const mode = (themeModes as Record<string, ThemeMode>)[defaultThemeSlug] ?? 'system';

/** The whole page: one route's component under the site theme. */
export function Root({Page}: {Page: ComponentType}) {
  return (
    <Theme theme={themes[defaultThemeSlug]} mode={mode}>
      <Page />
    </Theme>
  );
}
