"use strict";

// Generated from editor/kirn-syntax/spec/kirn.json's lexical contract.
// Keep this definition display-only: parsing and diagnostics belong to kirn-lsp.
module.exports = function kirn(hljs) {
  const KEYWORDS = [
    "fn", "var", "if", "elif", "else", "while", "for", "in", "return",
    "break", "continue", "match", "case", "struct", "enum", "trait", "impl",
    "import", "export", "pub", "defer", "spawn", "chan", "select", "try",
    "raise", "catch", "unsafe", "extern", "new", "box", "self", "async",
    "await", "Self", "and", "or", "not", "is", "as", "pass", "class",
    "interface", "record", "implements", "extends", "dynamic", "del", "pr",
    "local", "global", "temp", "bucket", "mut", "immut", "signed", "unsigned"
  ];
  const TYPES = [
    "Int", "UInt", "Float", "UFloat", "Bool", "Str", "String", "Char", "BigInt",
    "Rational", "Decimal", "Complex", "ISize", "USize", "list", "dict", "set",
    "tuple", "option", "result", "any", "dynamic"
  ];
  const INTERPOLATION = {
    className: "subst",
    begin: /\{/,
    end: /\}/,
    keywords: { keyword: KEYWORDS }
  };
  const F_STRING = {
    className: "string",
    begin: /f"/,
    end: /"/,
    contains: [hljs.BACKSLASH_ESCAPE, INTERPOLATION]
  };
  const STRING = {
    className: "string",
    variants: [
      { begin: /"/, end: /"/, contains: [hljs.BACKSLASH_ESCAPE] },
      { begin: /'/, end: /'/, contains: [hljs.BACKSLASH_ESCAPE] }
    ]
  };
  return {
    name: "Kirn",
    aliases: ["kn"],
    case_insensitive: false,
    keywords: {
      keyword: KEYWORDS,
      literal: ["true", "false", "none", "None"]
    },
    contains: [
      hljs.HASH_COMMENT_MODE,
      F_STRING,
      STRING,
      hljs.C_NUMBER_MODE,
      { className: "type", begin: new RegExp("\\b(?:" + TYPES.join("|") + ")\\b") }
    ]
  };
};
