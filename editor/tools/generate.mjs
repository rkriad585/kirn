#!/usr/bin/env node
import fs from 'node:fs';
import path from 'node:path';

const root = path.resolve(import.meta.dirname, '..');
const specPath = path.join(root, 'kirn-syntax/spec/kirn.json');
const outDir = path.join(root, 'generated');
const manifestPath = path.join(outDir, 'kirn.tokens.json');
const tmPath = path.join(root, '..', 'editors/vscode/syntaxes/kirn.tmLanguage.json');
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
const rx = values => values.map(value => value.replace(/[.*+?^${}()|[\]\\]/g, '\\$&')).join('|');
const tmGrammar = {
  name: 'Kirn', scopeName: spec.scopeName, fileTypes: ['kn'],
  patterns: [{ include: '#comments' }, { include: '#strings' }, { include: '#numbers' },
    { include: '#keywords' }, { include: '#types' }, { include: '#operators' }],
  repository: {
    comments: { match: '#.*$', name: 'comment.line.number-sign.kirn' },
    strings: { patterns: [
      { begin: '\\b[rbcf]"', end: '"', name: 'string.quoted.double.kirn', patterns: [{ match: '\\\\.', name: 'constant.character.escape.kirn' }] },
      { begin: '"', end: '"', name: 'string.quoted.double.kirn', patterns: [{ match: '\\\\.', name: 'constant.character.escape.kirn' }] },
      { begin: "'", end: "'", name: 'string.quoted.single.kirn', patterns: [{ match: '\\\\.', name: 'constant.character.escape.kirn' }] }
    ] },
    numbers: { match: '\\b(?:0[xX][0-9A-Fa-f_]+|0[bB][01_]+|0[oO][0-7_]+|[0-9][0-9_]*(?:\\.[0-9_]+)?(?:[eE][+-]?[0-9_]+)?)\\b', name: 'constant.numeric.kirn' },
    keywords: { match: `\\b(?:${rx(spec.keywords)})\\b`, name: 'keyword.control.kirn' },
    types: { match: `\\b(?:${rx(spec.types)})\\b`, name: 'storage.type.kirn' },
    operators: { match: `(?:${rx([...spec.operators, ...spec.punctuation])})`, name: 'keyword.operator.kirn' }
  }
};
const renderedTm = JSON.stringify(tmGrammar, null, 2) + '\n';
if (check) {
  if (!fs.existsSync(manifestPath) || fs.readFileSync(manifestPath, 'utf8') !== rendered) {
    console.error('generated Kirn token manifest is stale; run node editor/tools/generate.mjs');
    process.exit(1);
  }
  if (!fs.existsSync(tmPath) || fs.readFileSync(tmPath, 'utf8') !== renderedTm) {
    console.error('VS Code TextMate grammar is stale; run node editor/tools/generate.mjs');
    process.exit(1);
  }
} else {
  fs.mkdirSync(outDir, { recursive: true });
  fs.writeFileSync(manifestPath, rendered);
  fs.writeFileSync(tmPath, renderedTm);
}
