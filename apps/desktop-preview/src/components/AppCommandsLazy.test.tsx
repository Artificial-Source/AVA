import { act, fireEvent, render, screen, waitFor, within } from '@testing-library/react';
import { afterEach, beforeEach, expect, it, vi } from 'vitest';
import { installDialogTestSupport } from '../screens/dialogTestSupport';
import type * as AppCommands from './AppCommands';

beforeEach(installDialogTestSupport);
afterEach(() => vi.doUnmock('./AppCommands'));

const newChat = { key: '9', code: 'Digit9', ctrlKey: true, shiftKey: true };

async function startPendingCommands() {
  const pending = { ...Promise.withResolvers<void>(), loads: 0, calls: 0 };
  // A statically imported shell would reuse the previous test's resolved command module.
  vi.resetModules();
  vi.doMock('./AppCommands', async (original) => {
    const actual = await original<typeof AppCommands>();
    pending.loads++;
    await pending.promise;
    return {
      runAppCommand: (...args: Parameters<typeof actual.runAppCommand>) => { pending.calls++; actual.runAppCommand(...args); },
      runAppAction: (...args: Parameters<typeof actual.runAppAction>) => { pending.calls++; return actual.runAppAction(...args); },
    };
  });
  const { AppShell } = await import('./AppShell');
  render(<AppShell />); expect(pending.loads).toBe(0);
  const transcript = screen.getByRole('region', { name: /^Conversation:/ }); transcript.focus();
  expect(fireEvent.keyDown(transcript, newChat)).toBe(false);
  await waitFor(() => expect(pending.loads).toBe(1));
  expect(fireEvent.keyDown(transcript, newChat)).toBe(false);
  expect(transcript).toHaveFocus();
  expect(screen.getByRole('heading', { level: 1 })).toHaveTextContent('Remember search filters');
  return pending;
}

it('loads keyboard commands on activation and creates only one chat for two shortcuts pending on the same target', async () => {
  const pending = await startPendingCommands();
  await act(async () => { pending.resolve(); await vi.dynamicImportSettled(); });
  expect(pending.calls).toBe(1);
  expect(screen.getByRole('heading', { level: 1 })).toHaveTextContent('New chat 1');
  const projects = within(screen.getByRole('navigation', { name: 'All project chats' }));
  expect(projects.getAllByRole('button', { name: /^New chat \d+$/ })).toHaveLength(1);
  expect(screen.queryByText('New chat 2')).not.toBeInTheDocument();
});

it('discards a pending command after target replacement and accepts a fresh shortcut', async () => {
  const pending = await startPendingCommands();
  fireEvent.click(within(screen.getByRole('navigation', { name: 'All project chats' })).getByRole('button', { name: 'Export date range Attention' }));
  await act(async () => { pending.resolve(); await vi.dynamicImportSettled(); });
  expect(pending.calls).toBe(0);
  expect(screen.getByRole('heading', { level: 1 })).toHaveTextContent('Export date range'); expect(screen.queryByText('New chat 1')).not.toBeInTheDocument();
  const current = screen.getByRole('region', { name: /^Conversation:/ }); current.focus(); fireEvent.keyDown(current, newChat);
  await waitFor(() => expect(screen.getByRole('heading', { level: 1 })).toHaveTextContent('New chat 1'));
  expect(pending.calls).toBe(1);
  expect(screen.queryByText('New chat 2')).not.toBeInTheDocument();
});
