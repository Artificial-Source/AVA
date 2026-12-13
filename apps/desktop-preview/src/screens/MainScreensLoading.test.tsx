import { act, fireEvent, render, screen, within } from '@testing-library/react';
import { expect, it, vi } from 'vitest';
import { AppShell } from '../components/AppShell';
import type { MainScreensProps } from './MainScreens';
import { installDialogTestSupport } from './dialogTestSupport';

// React.lazy caches its first import. Only this file holds the screen module pending.
const host = vi.hoisted(() => ({ ...Promise.withResolvers<void>(), props: null as MainScreensProps | null, loads: 0 }));
vi.mock('./MainScreens', async () => {
  host.loads++;
  await host.promise;
  return { default: (props: MainScreensProps) => {
    host.props = props;
    return <div><h1>Loaded settings</h1><button onClick={props.onDismiss}>Back to chat</button></div>;
  } };
});

it('defers screen content and makes pending cancellation, reopen and latest target safe without sending or retargeting the background', async () => {
  installDialogTestSupport();
  render(<AppShell />);
  expect(host.loads).toBe(0); expect(host.props).toBeNull();
  const sidebar = screen.getByRole('complementary', { name: 'Projects and chats' });
  const projectChats = within(screen.getByRole('navigation', { name: 'All project chats' }));
  const exportChat = projectChats.getByRole('button', { name: 'Export date range Attention' });
  const keyboardChat = projectChats.getByRole('button', { name: 'Keyboard navigation Working' });
  const newChat = screen.getByRole('button', { name: 'New chat' }); const settings = screen.getByRole('button', { name: 'Settings' });
  const messages = screen.queryAllByRole('article', { name: 'Your message' }).length;
  const model = screen.getByRole('button', { name: 'Model for this chat' }); model.focus(); fireEvent.click(model);
  const pending = screen.getByRole('dialog', { name: 'Loading models' }); expect(pending).toHaveAttribute('open');
  const draft = screen.getByRole('textbox'); const original = (draft as HTMLTextAreaElement).value;
  fireEvent.click(screen.getByRole('button', { name: 'Send' }));
  fireEvent.keyDown(draft, { key: 'Enter', ctrlKey: true });
  fireEvent.change(draft, { target: { value: 'Blocked draft change' } });
  fireEvent.click(exportChat); fireEvent.click(newChat); fireEvent.click(settings);
  fireEvent.click(screen.getByRole('button', { name: /^Working Review back navigation/ }));
  expect(screen.getByRole('heading', { level: 1 })).toHaveTextContent('Remember search filters');
  expect(screen.getByRole('textbox')).toHaveValue(original);
  expect(screen.queryAllByRole('article', { name: 'Your message' })).toHaveLength(messages);
  fireEvent.keyDown(pending, { key: 'Escape', isComposing: true }); expect(pending).toBeInTheDocument();
  fireEvent.keyDown(pending, { key: 'Escape' }); expect(pending).not.toBeInTheDocument(); expect(model).toHaveFocus();
  settings.focus(); fireEvent.click(settings);
  const page = screen.getByRole('region', { name: 'Settings page' });
  const pendingBack = within(page).getByRole('button', { name: 'Back to chat' });
  expect(page).toHaveFocus(); expect(screen.queryByRole('dialog')).not.toBeInTheDocument();
  expect(within(page).getByRole('status')).toHaveTextContent('Loading…');
  expect(sidebar).toBeInTheDocument(); expect(sidebar).not.toBeVisible();
  expect(sidebar).toHaveAttribute('hidden'); expect(sidebar).toHaveAttribute('inert');
  expect(screen.queryByRole('complementary', { name: 'Projects and chats' })).not.toBeInTheDocument();
  expect(screen.queryByRole('navigation', { name: 'All project chats' })).not.toBeInTheDocument();
  expect(screen.queryByRole('button', { name: 'New chat' })).not.toBeInTheDocument();
  expect(screen.queryByRole('button', { name: 'Settings' })).not.toBeInTheDocument();
  // Retained controls have no authority even before the Settings body loads.
  fireEvent.change(draft, { target: { value: 'Hidden draft edit' } }); fireEvent.submit(draft.closest('form')!);
  fireEvent.click(exportChat); fireEvent.click(keyboardChat); fireEvent.click(newChat); fireEvent.click(settings);
  expect(screen.getByRole('region', { name: 'Settings page' })).toBe(page); expect(draft).toHaveValue(original);
  fireEvent.click(pendingBack);
  expect(page).not.toBeInTheDocument(); expect(settings).toHaveFocus(); expect(settings).toBeVisible();
  expect(screen.getByRole('complementary', { name: 'Projects and chats' })).toBe(sidebar);
  expect(sidebar).not.toHaveAttribute('hidden'); expect(sidebar).not.toHaveAttribute('inert');
  expect(screen.getByRole('heading', { level: 1 })).toHaveTextContent('Remember search filters');
  fireEvent.click(within(screen.getByRole('navigation', { name: 'All project chats' })).getByRole('button', { name: 'Keyboard navigation Working' }));
  const stop = screen.getByRole('button', { name: 'Stop' });
  fireEvent.click(settings); fireEvent.click(stop);
  expect(screen.getByRole('region', { name: 'Settings page' })).toBeInTheDocument();
  await act(async () => { host.resolve(); await host.promise; });
  await screen.findByRole('heading', { name: 'Loaded settings' });
  expect(host.props?.request).toMatchObject({ kind: 'settings', version: 3, parentChatId: 'keyboard-navigation', inspectedChildId: null });
  expect(screen.getByRole('region', { name: 'Settings page' })).toBeInTheDocument();
  expect(sidebar).toHaveAttribute('hidden'); expect(sidebar).toHaveAttribute('inert');
  fireEvent.click(screen.getByRole('button', { name: 'Back to chat' })); expect(settings).toHaveFocus(); expect(sidebar).toBeVisible();
  expect(screen.queryByRole('dialog')).not.toBeInTheDocument(); expect(screen.getByRole('button', { name: 'Model for this chat' })).toHaveTextContent('Aster Mini');
  expect(screen.getByRole('button', { name: 'Stop' })).toBeVisible();
});
