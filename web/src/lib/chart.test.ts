import assert from 'node:assert/strict';
import { describe, it } from 'node:test';

import { niceTop } from './chart.ts';

describe('niceTop', () => {
  it('rounds an axis top up to 1, 2 or 5 x 10^n', () => {
    assert.equal(niceTop(0), 1);
    assert.equal(niceTop(0.8), 1);
    assert.equal(niceTop(1.2), 2);
    assert.equal(niceTop(3), 5);
    assert.equal(niceTop(7.5), 10);
    assert.equal(niceTop(1234), 2000);
  });
});
