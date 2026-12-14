import { StrictMode } from 'react';
import { act, render, screen, waitFor } from '@testing-library/react';
import { expect, it, vi } from 'vitest';
import type { ThemedToken } from 'shiki/types';
import { CodeBlock } from './CodeBlock';

const engine = vi.hoisted(() => ({ loads: 0, highlight: vi.fn<(text: string) => Promise<ThemedToken[][]>>() }));
vi.mock('../highlight', () => {
  engine.loads++;
  return { highlightTypeScript: engine.highlight };
});

const label = 'stream.ts, illustrative TypeScript';
const block = (code: string, partial = false) => (
  <StrictMode><CodeBlock filename="stream.ts" code={code} partial={partial} /></StrictMode>
);
const tokens = (content: string): ThemedToken[][] => [[{ content, color: '#ffffff', offset: 0 }]];

it('loads only at stream completion and discards earlier and unmounted highlight results', async () => {
  const replaced = Promise.withResolvers<ThemedToken[][]>();
  const unmounted = Promise.withResolvers<ThemedToken[][]>();
  engine.highlight.mockReturnValueOnce(replaced.promise).mockReturnValueOnce(unmounted.promise);

  const view = render(block('const', true));
  const output = screen.getByLabelText(label);
  for (const prefix of ['const text = "', `const text = "${'x'.repeat(1000)}`]) {
    view.rerender(block(prefix, true));
    expect(screen.getByLabelText(label)).toBe(output);
    expect(output.textContent).toBe(prefix);
  }
  await act(async () => { await vi.dynamicImportSettled(); });
  expect(engine.loads).toBe(0);
  expect(engine.highlight).not.toHaveBeenCalled();

  const final = 'const text = "final";';
  view.rerender(block(final));
  await waitFor(() => expect(engine.highlight).toHaveBeenCalledExactlyOnceWith(final));
  view.rerender(block('next partial', true));
  await act(async () => { replaced.resolve(tokens('stale replacement')); });
  expect(output.textContent).toBe('next partial');

  // The next stream can finish with identical source. A stale result must not
  // appear even when its source matches the currently displayed code again.
  view.rerender(block(final));
  expect(output.textContent).toBe(final);
  await waitFor(() => expect(engine.highlight).toHaveBeenCalledTimes(2));
  view.unmount();
  expect(output).not.toBeInTheDocument();

  const fresh = Promise.withResolvers<ThemedToken[][]>();
  engine.highlight.mockReturnValueOnce(fresh.promise);
  // Start the new instance mid-stream so StrictMode's mount replay occurs
  // while highlighting is off, just as it did for the first instance.
  const next = render(block('const text', true));
  const nextOutput = screen.getByLabelText(label);
  next.rerender(block(final));
  await waitFor(() => expect(engine.highlight).toHaveBeenCalledTimes(3));
  await act(async () => { unmounted.resolve(tokens('stale unmount')); });
  expect(nextOutput.textContent).toBe(final);
  await act(async () => { fresh.resolve(tokens('fresh highlight')); });
  expect(screen.getByLabelText(label)).toBe(nextOutput);
  expect(nextOutput.textContent).toBe('fresh highlight');
  expect(engine.highlight.mock.calls).toEqual([[final], [final], [final]]);
});
