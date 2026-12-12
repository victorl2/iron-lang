import type {ReactNode} from 'react';
import {Section} from '@astryxdesign/core/Section';
import {VStack} from '@astryxdesign/core/Stack';
import {Heading, Text} from '@astryxdesign/core/Text';

type PageSectionProps = {
  id?: string;
  title: string;
  subtitle?: ReactNode;
  variant?: 'transparent' | 'muted';
  /** Widest the section's content grows. */
  maxWidth?: number;
  align?: 'start' | 'center';
  children?: ReactNode;
};

/** One titled band of a marketing page, centred on the page at a readable width. */
export function PageSection({
  id,
  title,
  subtitle,
  variant = 'transparent',
  maxWidth = 1120,
  align = 'start',
  children,
}: PageSectionProps) {
  return (
    <Section variant={variant} padding={8} paddingBlock={10} id={id}>
      <VStack gap={8} maxWidth={maxWidth} style={{marginInline: 'auto'}}>
        <VStack gap={2} hAlign={align}>
          <Heading level={2} justify={align} textWrap="balance">
            {title}
          </Heading>
          {subtitle && (
            <Text type="large" color="secondary" justify={align} textWrap="balance">
              {subtitle}
            </Text>
          )}
        </VStack>
        {children}
      </VStack>
    </Section>
  );
}
