import type {CSSProperties, ReactNode} from 'react';
import {Divider} from '@astryxdesign/core/Divider';
import {Grid} from '@astryxdesign/core/Grid';
import {Link} from '@astryxdesign/core/Link';
import {VStack} from '@astryxdesign/core/Stack';
import {Heading, Text} from '@astryxdesign/core/Text';

export type LedgerRow = {
  title: ReactNode;
  body: ReactNode;
  /** A mark shown before the title. */
  icon?: ReactNode;
  /** A destination for the row: its label and where it goes. */
  link?: readonly [string, string];
};

type LedgerProps = {
  rows: LedgerRow[];
  /** Number each row, for steps that happen in order. */
  isNumbered?: boolean;
};

const withIcon: CSSProperties = {display: 'flex', alignItems: 'center', alignSelf: 'start', gap: 'var(--spacing-3)'};
const numeral: CSSProperties = {minWidth: 'var(--spacing-8)'};

/**
 * Facts as ruled rows: the name on the left, what it means on the right.
 * Used where a row of look-alike cards would otherwise go.
 */
export function Ledger({rows, isNumbered = false}: LedgerProps) {
  return (
    <VStack gap={0}>
      {rows.map((row, index) => (
        <VStack gap={0} key={index}>
          <Divider />
          <Grid columns={{minWidth: 260, max: 2}} columnGap={8} rowGap={2} style={{paddingBlock: 'var(--spacing-5)'}}>
            <Heading level={3} style={row.icon ? withIcon : undefined}>
              {row.icon}
              {isNumbered && (
                <Text type="code" color="secondary" hasTabularNumbers style={numeral} display="inline">
                  {String(index + 1).padStart(2, '0')}{' '}
                </Text>
              )}
              {row.title}
            </Heading>
            <VStack gap={2}>
              <Text color="secondary">{row.body}</Text>
              {row.link && <Link href={row.link[1]}>{row.link[0]}</Link>}
            </VStack>
          </Grid>
        </VStack>
      ))}
      <Divider />
    </VStack>
  );
}
