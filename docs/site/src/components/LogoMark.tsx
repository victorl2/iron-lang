import type {CSSProperties} from 'react';
import {Center} from '@astryxdesign/core/Center';
import {VStack} from '@astryxdesign/core/Stack';
import {Text} from '@astryxdesign/core/Text';

const mark: CSSProperties = {
  width: 'var(--spacing-8)',
  height: 'var(--spacing-8)',
  borderRadius: 'var(--radius-element)',
  background: 'var(--color-accent)',
  color: 'var(--color-on-accent)',
};

/** The "Fe" tile: Iron's chemical symbol on the accent colour. */
export function LogoMark() {
  return (
    <Center style={mark} aria-hidden="true">
      <Text type="label" weight="semibold" color="inherit">
        Fe
      </Text>
    </Center>
  );
}

const cell: CSSProperties = {
  width: 'var(--spacing-12)',
  padding: 'var(--spacing-1) var(--spacing-1-5)',
  borderRadius: 'var(--radius-element)',
  border: 'var(--border-width, 1px) solid var(--color-accent)',
  color: 'var(--color-text-accent)',
};

/** Iron as the periodic table sets it: atomic number 26, symbol Fe. */
export function ElementCell() {
  return (
    <VStack gap={0} style={cell} aria-hidden="true">
      <Text type="code" size="xsm" color="inherit" hasTabularNumbers>
        26
      </Text>
      <Text type="large" weight="semibold" color="inherit">
        Fe
      </Text>
    </VStack>
  );
}
