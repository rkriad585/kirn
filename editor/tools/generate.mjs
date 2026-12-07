#!/usr/bin/env node
import fs from 'node:fs';
import path from 'node:path';

const root = path.resolve(import.meta.dirname, '..');
const specPath = path.join(root, 'kirn-syntax/spec/kirn.json');
const outDir = path.join(root, 'generated');
const manifestPath = path.join(outDir, 'kirn.tokens.json');
const check = process.argv.includes('--check');
const spec = JSON.parse(fs.readFileSync(specPath, 'utf8'));
const manifest = {
  schema: spec.schema,
  language: spec.language,
  scopeName: spec.scopeName,
  extensions: spec.extensions,
  comments: spec.comments,
  keywords: [...spec.keywords].sort(),
  operators: [...spec.operators].sort((a, b) => b.length - a.length || a.localeCompare(b)),
  punctuation: spec.punctuation,
  types: [...spec.types].sort()
};
const rendered = JSON.stringify(manifest, null, 2) + '\n';
if (check) {
  if (!fs.existsSync(manifestPath) || fs.readFileSync(manifestPath, 'utf8') !== rendered) {
    console.error('generated Kirn token manifest is stale; run node editor/tools/generate.mjs');
    process.exit(1);
  }
} else {
  fs.mkdirSync(outDir, { recursive: true });
  fs.writeFileSync(manifestPath, rendered);
}
