import { expect, it } from 'vitest';
import { lengthInput, metresText } from '../../src/domain/lengthInput';

it('converts typed tenths to integer mm or cable metres without clamping', () => {
  for (const text of ['2,5', '2.5']) {
    expect(lengthInput(text, 'distance')).toBe(2500);
    expect(lengthInput(text, 'cable')).toBe(2.5);
  }
  for (const text of ['', '2,', '2.', '2,55', '2.55', '-1', '0', '1e1', '1.2,3', 'Infinity', 'NaN', '2147483.7']) {
    expect(lengthInput(text, 'distance')).toBeNull();
    expect(lengthInput(text, 'cable')).toBeNull();
  }
  expect(lengthInput('20', 'distance')).toBe(20000);
  expect(lengthInput('2147483.6', 'distance')).toBe(2147483600);
  expect(lengthInput('0.1', 'cable')).toBe(0.1);
  expect(lengthInput('100.0', 'cable')).toBe(100);
  expect(lengthInput('100.1', 'cable')).toBeNull();
  expect(metresText(2.298, 'uk')).toBe('2,298');
  expect(metresText(8.03, 'en')).toBe('8.03');
});
