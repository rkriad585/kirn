package kirn.lang.lexer;

import com.intellij.lexer.FlexLexer;
import com.intellij.psi.TokenType;
import com.intellij.psi.tree.IElementType;
import kirn.lang.psi.KirnTokenType;

%%
%class KirnLexer
%implements FlexLexer
%unicode
%function advance
%type IElementType

LineTerminator = \r?\n
WhiteSpace = [ \t\f]+ | {LineTerminator}
Identifier = [A-Za-z_][A-Za-z0-9_]*
Number = [0-9][0-9_]*
String = \"([^\"\\\n]|\\.)*\"

%%

{WhiteSpace} { return TokenType.WHITE_SPACE; }
"#"[^\r\n]* { return KirnTokenType.COMMENT; }
"fn" { return KirnTokenType.FN; }
"var" { return KirnTokenType.VAR; }
"if" { return KirnTokenType.IF; }
"else" { return KirnTokenType.ELSE; }
"return" { return KirnTokenType.RETURN; }
{String} { return KirnTokenType.STRING; }
{Number} { return KirnTokenType.NUMBER; }
{Identifier} { return KirnTokenType.IDENTIFIER; }
[^] { return TokenType.BAD_CHARACTER; }
