export const renameTitleLimit = 256;

export function singleLineTitle(value: string) {
  return value.replace(/\s+/gu, ' ').trim();
}

// Count the code points we would store. Unlike generated titles, a manual rename is never clipped.
export function renameTitle(value: string) {
  const title = typeof value === 'string' ? singleLineTitle(value) : '';
  let remaining = renameTitleLimit;
  for (const _ of title) remaining--;
  return { title, remaining, valid: title !== '' && remaining >= 0 };
}
