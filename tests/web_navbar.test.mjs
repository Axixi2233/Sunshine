/** @file Navigation branding and link highlighting regression tests. */
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { isCurrentNavigationLink } from '../src_assets/common/assets/web/navigation.js';

test('renders the navbar brand icon in a 26 pixel square', () => {
  const navbar = readFileSync(new URL('../src_assets/common/assets/web/Navbar.vue', import.meta.url), 'utf8');
  const brand = navbar.match(/<a class="navbar-brand[^"]*"[^>]*>([\s\S]*?)<\/a>/)?.[1];
  assert.ok(brand, 'Navbar brand link is missing');
  assert.match(brand, /<img [^>]*\bwidth="26" height="26"/);
});

test('highlights the current local page including its trailing-slash form', () => {
  assert.equal(isCurrentNavigationLink('./config', 'https://localhost:47990/config'), true);
  assert.equal(isCurrentNavigationLink('/config', 'https://localhost:47990/config/'), true);
  assert.equal(isCurrentNavigationLink('./', 'https://localhost:47990/'), true);
  assert.equal(isCurrentNavigationLink('./pin', 'https://localhost:47990/config'), false);
});

test('external app links stay inactive when their pathname matches the home page', () => {
  assert.equal(isCurrentNavigationLink('https://www.axixi.top/', 'https://localhost:47990/'), false);
  assert.equal(isCurrentNavigationLink('https://localhost:47991/', 'https://localhost:47990/'), false);
});

test('missing and placeholder destinations stay inactive', () => {
  for (const href of [null, '', '#']) {
    assert.equal(isCurrentNavigationLink(href, 'https://localhost:47990/'), false);
  }
});
