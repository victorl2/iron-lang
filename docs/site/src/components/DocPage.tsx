import {useMemo, type ReactNode} from 'react';
import {Layout, LayoutContent} from '@astryxdesign/core/Layout';
import {SideNav, SideNavItem, SideNavSection} from '@astryxdesign/core/SideNav';
import {VStack} from '@astryxdesign/core/Stack';
import {DocMarkdown, parseDocHeadings, stripComments, type DocHeading} from './DocMarkdown';
import {DOCS_NAV} from '../site';
import {SiteShell} from './SiteShell';

type DocPageProps = {
  /** The guide being shown, as its href, when the page is one. */
  current?: string;
  markdown: string;
  examples?: Record<string, string>;
  /** Shown above the document: a title block or a note about the page. */
  header?: ReactNode;
  /** Side navigation shown above the page's own sections. */
  sideNavStart?: ReactNode;
  /** Deepest heading level listed in the side navigation. */
  outlineDepth?: 2 | 3;
};

type OutlineSection = DocHeading & {children: DocHeading[]};

function outlineSections(headings: Map<string, DocHeading>, depth: number): OutlineSection[] {
  const sections: OutlineSection[] = [];
  for (const heading of headings.values()) {
    if (heading.level === 2) sections.push({...heading, children: []});
    else if (heading.level === 3 && depth >= 3) sections[sections.length - 1]?.children.push(heading);
  }
  return sections;
}

/** A long Markdown document with its sections in the side navigation. */
export function DocPage({current, markdown: source, examples, header, sideNavStart, outlineDepth = 3}: DocPageProps) {
  const markdown = useMemo(() => stripComments(source), [source]);
  const headings = useMemo(() => parseDocHeadings(markdown), [markdown]);
  const sections = useMemo(() => outlineSections(headings, outlineDepth), [headings, outlineDepth]);
  return (
    <SiteShell
      current="/docs/"
      sideNav={
        <SideNav>
          <SideNavSection title="Docs">
            {DOCS_NAV.map(item => (
              <SideNavItem key={item.href} label={item.label} href={item.href} size="sm" isSelected={item.href === current} />
            ))}
          </SideNavSection>
          {sideNavStart}
          <SideNavSection title="On this page">
            {sections.map(section => (
              <SideNavItem
                key={section.id}
                label={section.label}
                href={`#${section.id}`}
                size="sm"
                collapsible={{defaultIsCollapsed: true}}>
                {section.children.length > 0
                  ? section.children.map(child => (
                      <SideNavItem
                        key={child.id}
                        // Drop the "6.3 " numbering: the section carries it.
                        label={child.label.replace(/^\d+\.\d+\s+/, '')}
                        href={`#${child.id}`}
                        size="sm"
                      />
                    ))
                  : undefined}
              </SideNavItem>
            ))}
          </SideNavSection>
        </SideNav>
      }>
      <Layout
        height="auto"
        contentWidth={860}
        content={
          <LayoutContent role="main" isScrollable={false} padding={8}>
            <VStack gap={6}>
              {header}
              <DocMarkdown headings={headings} examples={examples}>
                {markdown}
              </DocMarkdown>
            </VStack>
          </LayoutContent>
        }
      />
    </SiteShell>
  );
}
