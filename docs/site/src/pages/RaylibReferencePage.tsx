import {SideNavItem, SideNavSection} from '@astryxdesign/core/SideNav';
import {VStack} from '@astryxdesign/core/Stack';
import {Heading, Text} from '@astryxdesign/core/Text';
import {DocPage} from '../components/DocPage';
import {RAYLIB_REFERENCE_NAV} from '../site';

type Props = {slug: string; title: string; subtitle: string; markdown: string};

export function RaylibReferencePage({slug, title, subtitle, markdown}: Props) {
  return (
    <DocPage
      markdown={markdown}
      outlineDepth={2}
      header={
        <VStack gap={2}>
          <Heading level={1}>{title}</Heading>
          <Text type="large" color="secondary">
            {subtitle}
          </Text>
        </VStack>
      }
      sideNavStart={
        <>
          {RAYLIB_REFERENCE_NAV.map(section => (
            <SideNavSection key={section.title} title={section.title}>
              {section.pages.map(([page, label]) => (
                <SideNavItem
                  key={page}
                  label={label}
                  href={`/raylib/reference/${page}.html`}
                  isSelected={page === slug}
                  size="sm"
                />
              ))}
            </SideNavSection>
          ))}
          <SideNavSection title="Links">
            <SideNavItem label="Raylib guide" href="/raylib/" size="sm" />
            <SideNavItem label="raylib cheatsheet" href="https://www.raylib.com/cheatsheet/cheatsheet.html" size="sm" />
          </SideNavSection>
        </>
      }
    />
  );
}
