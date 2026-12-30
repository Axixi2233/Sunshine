/** @file Product branding regression tests. */
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { brandText, productName } from '../src_assets/common/assets/web/branding.js';

test('Simplified Chinese covers login and newly added display and encoder settings', () => {
  const zh = JSON.parse(readFileSync(new URL('../src_assets/common/assets/web/public/assets/locale/zh.json', import.meta.url), 'utf8'));
  const en = JSON.parse(readFileSync(new URL('../src_assets/common/assets/web/public/assets/locale/en.json', import.meta.url), 'utf8'));
  for (const key of Object.keys(en.login)) {
    assert.match(zh.login[key], /[\u3400-\u9fff]/, key);
  }
  for (const key of Object.keys(en.config).filter(key => /^(virtual_display_|amd_max_au_size|fp16_sdr_gamma_encoded)/.test(key))) {
    assert.match(zh.config[key], /[\u3400-\u9fff]/, key);
  }
});

test('configuration sidebar, search and options have Simplified Chinese translations', () => {
  const web = new URL('../src_assets/common/assets/web/', import.meta.url);
  const page = readFileSync(new URL('config.html', web), 'utf8');
  const en = JSON.parse(readFileSync(new URL('public/assets/locale/en.json', web), 'utf8')).config;
  const zh = JSON.parse(readFileSync(new URL('public/assets/locale/zh.json', web), 'utf8')).config;
  const tabIds = Array.from(page.matchAll(/\bid: "([^"]+)"/g), match => match[1]);
  assert.ok(tabIds.length > 6);
  assert.deepEqual(Object.keys(en.tabs).sort(), tabIds.sort());
  assert.deepEqual(Object.keys(zh.tabs).sort(), tabIds);
  for (const id of tabIds) {
    assert.match(zh.tabs[id], /[\u3400-\u9fff]/, id);
  }
  assert.ok(page.includes("{{ $t('config.tabs.' + tab.id) }}"));
  for (const key of ['search_no_results', 'search_result_count', 'ds5_back_as_touchpad_click', 'ds5_back_as_touchpad_click_desc']) {
    assert.match(zh[key], /[\u3400-\u9fff]/, key);
  }
});

test('file transfer refers to the supported clients in both languages', () => {
  const locale = new URL('../src_assets/common/assets/web/public/assets/locale/', import.meta.url);
  const en = JSON.parse(readFileSync(new URL('en.json', locale), 'utf8')).file_transfer;
  const zh = JSON.parse(readFileSync(new URL('zh.json', locale), 'utf8')).file_transfer;
  assert.match(zh.intro, /月光\/星光-阿西西/);
  assert.match(en.intro, /Moonlight \/ Starlight · Axixi/);
  for (const key of ['intro', 'enable_desc', 'receive_desc', 'shortcuts_desc']) {
    assert.doesNotMatch(zh[key], /安卓/);
    assert.doesNotMatch(en[key], /Android/);
  }
});

test('PIN pairing places the localized QR card after the manual form', () => {
  const web = new URL('../src_assets/common/assets/web/', import.meta.url);
  const page = readFileSync(new URL('pin.html', web), 'utf8');
  const en = JSON.parse(readFileSync(new URL('public/assets/locale/en.json', web), 'utf8')).pin;
  const zh = JSON.parse(readFileSync(new URL('public/assets/locale/zh.json', web), 'utf8')).pin;

  assert.match(page, /id="form"[\s\S]*?id="pin-input"[\s\S]*?<\/form>\s*<section v-if="qrAvailable"/);
  for (const key of Object.keys(en).filter(key => key.startsWith('qr_'))) {
    assert.match(zh[key], /[\u3400-\u9fff]/, key);
  }
  assert.match(zh.qr_expires_in, /\{seconds\}/);
});

test('product name replaces both original and fork names in translated text', () => {
  assert.equal(productName, 'StarCore星核');
  assert.equal(brandText('你好，Sunshine·阿西西！'), '你好，StarCore星核！');
  assert.equal(brandText('Sign in to Sunshine'), 'Sign in to StarCore星核');
});

test('branding preserves repository links, executable names and service identifiers', () => {
  const text = 'https://github.com/LizardByte/Sunshine Sunshine.exe SunshineService /Sunshine';
  assert.equal(brandText(text), text);
});

test('Windows and web icons share valid multi-resolution ICO data', () => {
  const rootIcon = readFileSync(new URL('../sunshine.ico', import.meta.url));
  const webIcon = readFileSync(new URL('../src_assets/common/assets/web/public/images/sunshine.ico', import.meta.url));
  assert.deepEqual(rootIcon, webIcon);
  assert.equal(rootIcon.readUInt16LE(2), 1);
  const count = rootIcon.readUInt16LE(4);
  assert.equal(count, 8);
  for (let index = 0; index < count; index++) {
    const entry = 6 + index * 16;
    const length = rootIcon.readUInt32LE(entry + 8);
    const offset = rootIcon.readUInt32LE(entry + 12);
    assert.ok(offset + length <= rootIcon.length);
    assert.equal(rootIcon.subarray(offset, offset + 8).toString('hex'), '89504e470d0a1a0a');
  }
});

test('release update banners offer both GitHub and StarCore homepage downloads', () => {
  const web = new URL('../src_assets/common/assets/web/', import.meta.url);
  const page = readFileSync(new URL('index.html', web), 'utf8');
  const en = JSON.parse(readFileSync(new URL('public/assets/locale/en.json', web), 'utf8'));
  const zh = JSON.parse(readFileSync(new URL('public/assets/locale/zh.json', web), 'utf8'));

  assert.match(page, /const officialDownloadUrl = "https:\/\/www\.axixi\.top\/products\/starcore\/#downloads";/);
  assert.match(page, /:href="preReleaseVersion\.release\.html_url"[\s\S]*?:href="officialDownloadUrl"/);
  assert.match(page, /:href="githubVersion\.release\.html_url"[\s\S]*?:href="officialDownloadUrl"/);
  assert.equal(en.featured.website, 'Website');
  assert.equal(en.index.download, 'Download');
  assert.equal(zh.featured.website, '官网');
  assert.equal(zh.index.download, '下载');
});

test('release version and visible Windows identity are updated without renaming the executable', () => {
  const cmake = readFileSync(new URL('../CMakeLists.txt', import.meta.url), 'utf8');
  const resource = readFileSync(new URL('../src/platform/windows/windows.rc', import.meta.url), 'utf8');
  assert.match(cmake, /project\(Sunshine VERSION 1\.3\.3/);
  assert.match(resource, /^#define STARCORE_DISPLAY_NAME L"StarCore\\x661F\\x6838"$/m);
  assert.match(resource, /VALUE "FileDescription",\s+STARCORE_DISPLAY_NAME/);
  assert.match(resource, /VALUE "ProductName",\s+STARCORE_DISPLAY_NAME/);
});
