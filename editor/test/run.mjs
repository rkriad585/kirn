#!/usr/bin/env node
import fs from 'node:fs';
import path from 'node:path';
import { spawnSync } from 'node:child_process';

const root = path.resolve(import.meta.dirname, '..', '..');
const generator = path.join(root, 'editor/tools/generate.mjs');
const result = spawnSync(process.execPath, [generator, '--check'], { encoding: 'utf8' });
if (result.status !== 0) process.exit(result.status ?? 1);
const manifest = JSON.parse(fs.readFileSync(path.join(root, 'editor/generated/kirn.tokens.json'), 'utf8'));
const corpus = fs.readdirSync(path.join(root, 'editor/test/corpus')).filter(f => f.endsWith('.kn'));
if (corpus.length < 2) throw new Error('editor corpus is incomplete');
for (const file of corpus) {
  const text = fs.readFileSync(path.join(root, 'editor/test/corpus', file), 'utf8');
  for (const keyword of ['fn']) if (!new RegExp(`\\b${keyword}\\b`).test(text)) throw new Error(`${file}: missing ${keyword}`);
}
if (!manifest.keywords.includes('fn') || !manifest.operators.includes('->')) throw new Error('manifest is incomplete');
const tm = JSON.parse(fs.readFileSync(path.join(root, 'editors/vscode/syntaxes/kirn.tmLanguage.json'), 'utf8'));
if (tm.scopeName !== 'source.kirn' || !tm.repository.keywords.match.includes('fn')) throw new Error('TextMate artifact is incomplete');
const vim = fs.readFileSync(path.join(root, 'editors/vim/syntax/kirn.vim'), 'utf8');
if (!vim.includes('syntax keyword kirnKeyword') || !vim.includes("b:current_syntax = 'kirn'")) throw new Error('Vim artifact is incomplete');
console.log(`editor phase 0: ${corpus.length} corpus files and generated token manifest are valid`);
