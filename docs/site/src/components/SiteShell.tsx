import type {ReactNode} from 'react';
import {AppShell} from '@astryxdesign/core/AppShell';
import {TopNav, TopNavHeading, TopNavItem} from '@astryxdesign/core/TopNav';
import {GITHUB_REPO, NAV_ITEMS} from '../site';
import {LogoMark} from './LogoMark';
import {SiteFooter} from './SiteFooter';

type SiteShellProps = {
  /** The nav entry of the page being shown, as its href. */
  current?: string;
  sideNav?: ReactNode;
  /** The landing page carries the full footer; other pages the short one. */
  footer?: 'full' | 'short';
  children: ReactNode;
};

/** Every page: the top navigation, an optional side navigation, the page, and the footer. */
export function SiteShell({current, sideNav, footer = 'short', children}: SiteShellProps) {
  return (
    <AppShell
      height="auto"
      variant="surface"
      sideNav={sideNav}
      topNav={
        <TopNav
          label="Main navigation"
          heading={<TopNavHeading heading="Iron" headingHref="/" logo={<LogoMark />} logoLabel="Iron home" />}
          startContent={
            <>
              {NAV_ITEMS.map(item => (
                <TopNavItem key={item.href} label={item.label} href={item.href} isSelected={item.href === current} />
              ))}
              <TopNavItem label="Source Code" href={GITHUB_REPO} />
            </>
          }
        />
      }>
      {children}
      <SiteFooter variant={footer} />
    </AppShell>
  );
}
