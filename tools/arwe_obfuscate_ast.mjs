#!/usr/bin/env node
/*
 * Copyright (c) 2026 ALRIGROUP and its affiliates.
 *
 * ARWE Obfuscator v2 — CSP-Safe AST Obfuscation Helper
 * Uses javascript-obfuscator (BSD-2-Clause) with zero eval / new Function.
 */

import { existsSync, readFileSync, writeFileSync } from 'node:fs';
import { dirname, join, resolve } from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';
import vm from 'node:vm';

const __filename = fileURLToPath(import.meta.url);
const __dirname = dirname(__filename);

async function loadObfuscator() {
  const candidates = [];
  if (process.env.ARWE_OBFUSCATOR_PATH) {
    candidates.push(resolve(process.env.ARWE_OBFUSCATOR_PATH));
  }
  candidates.push(
    join(__dirname, '..', 'node_modules', 'javascript-obfuscator', 'dist', 'index.js'),
    join(process.cwd(), 'node_modules', 'javascript-obfuscator', 'dist', 'index.js'),
    join(process.cwd(), 'web', 'node_modules', 'javascript-obfuscator', 'dist', 'index.js'),
    '/home/alexsanderalri/Documents/ALRIGROUP/APPS/opendocs.web/node_modules/javascript-obfuscator/dist/index.js'
  );

  for (const cand of candidates) {
    if (existsSync(cand)) {
      const mod = await import(pathToFileURL(cand).href);
      const obf = mod.default || mod;
      if (obf && typeof obf.obfuscate === 'function') {
        return obf;
      }
    }
  }

  // Fallback to standard Node module resolution
  const mod = await import('javascript-obfuscator');
  return mod.default || mod;
}

const args = process.argv.slice(2);
const inPath = args[0] || null;
const outPath = args[1] || null;

let rawCode = '';
if (inPath && inPath !== '-') {
  rawCode = readFileSync(inPath, 'utf8');
} else {
  rawCode = readFileSync(0, 'utf8');
}

const JavaScriptObfuscator = await loadObfuscator();

const result = JavaScriptObfuscator.obfuscate(rawCode, {
  compact: true,
  controlFlowFlattening: false,
  deadCodeInjection: false,
  debugProtection: false,
  disableConsoleOutput: false,
  identifierNamesGenerator: 'hexadecimal',
  renameGlobals: false,
  rotateStringArray: true,
  selfDefending: false,
  shuffleStringArray: true,
  splitStrings: false,
  stringArray: true,
  stringArrayEncoding: ['base64'],
  stringArrayThreshold: 0.75,
  target: 'browser',
}).getObfuscatedCode();

if (/\beval\s*\(|new\s+Function\s*\(/.test(result)) {
  console.error('[arwe-obf-v2] REJECTED: obfuscated output contains eval() or new Function()');
  process.exit(2);
}

// Validate clean V8 parse before returning output (allow ES module import/export syntax)
try {
  new vm.Script(result, { filename: inPath || 'bundle.obf.js' });
} catch (err) {
  const msg = String(err && err.message || '');
  if (!/Unexpected token '(export|import)'|Cannot use import statement/.test(msg)) {
    throw err;
  }
}

if (outPath && outPath !== '-') {
  writeFileSync(outPath, result, 'utf8');
} else {
  process.stdout.write(result);
}
