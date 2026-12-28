import {Divider} from '@astryxdesign/core/Divider';
import {Grid} from '@astryxdesign/core/Grid';
import {HStack, VStack} from '@astryxdesign/core/Stack';
import {Link} from '@astryxdesign/core/Link';
import {Section} from '@astryxdesign/core/Section';
import {Heading, Text} from '@astryxdesign/core/Text';
import {GITHUB_REPO} from '../site';
import {LogoMark} from './LogoMark';

const COLUMNS = [
  {
    title: 'Learn',
    links: [
      ['Reference Manual', '/docs/'],
      ['Networking', '/networking/'],
      ['Projects', '/guide/'],
      ['Handling Failure', '/handling-failure/'],
      ['Raylib', '/raylib/'],
      ['Borrow Checking', '/borrow-checking/'],
      ['Examples', '/#examples'],
      ['Standard Library', '/docs/#9-the-standard-library'],
    ],
  },
  {
    title: 'Develop',
    links: [
      ['Install', '/install/'],
      ['LSP', '/lsp/'],
      ['Changelog', `${GITHUB_REPO}/blob/main/CHANGELOG.md`],
      ['Contributing', `${GITHUB_REPO}/blob/main/CONTRIBUTING.md`],
      ['llms.txt', '/llms.txt'],
    ],
  },
  {
    title: 'Community',
    links: [
      ['GitHub', GITHUB_REPO],
      ['Issues', `${GITHUB_REPO}/issues`],
      ['Iron logo (SVG)', '/iron.svg'],
      ['Iron wordmark (SVG)', '/iron-on-dark.svg'],
      ['Discussions', `${GITHUB_REPO}/discussions`],
    ],
  },
] as const;

function Credits() {
  return (
    <HStack gap={4} wrap="wrap" hAlign="between">
      <Text type="supporting" color="secondary">
        Apache 2.0 License
      </Text>
      <Text type="supporting" color="secondary">
        Created by{' '}
        <Link href="https://victorfts.com/" type="supporting" color="secondary" hasUnderline>
          Victor Ferreira T da Silva
        </Link>
      </Text>
    </HStack>
  );
}

export function SiteFooter({variant}: {variant: 'full' | 'short'}) {
  if (variant === 'short') {
    return (
      <Section padding={6} dividers={['top']}>
        <Credits />
      </Section>
    );
  }
  return (
    <Section variant="transparent" padding={8} dividers={['top']}>
      <VStack gap={8} maxWidth={1120} style={{marginInline: 'auto'}}>
        <Grid columns={{minWidth: 200, max: 4}} gap={8}>
          <VStack gap={3}>
            <HStack gap={3} vAlign="center">
              <LogoMark size={44} />
              <Text type="large" weight="medium">
                Iron
              </Text>
            </HStack>
            <Text type="supporting" color="secondary">
              A general-purpose native programming language with explicit control and readable code. Open source
              under the Apache 2.0 license.
            </Text>
          </VStack>
          {COLUMNS.map(column => (
            <VStack gap={3} key={column.title}>
              <Heading level={3}>{column.title}</Heading>
              {column.links.map(([label, href]) => (
                <Link key={href} href={href} color="secondary">
                  {label}
                </Link>
              ))}
            </VStack>
          ))}
        </Grid>
        <Divider />
        <Credits />
      </VStack>
    </Section>
  );
}
