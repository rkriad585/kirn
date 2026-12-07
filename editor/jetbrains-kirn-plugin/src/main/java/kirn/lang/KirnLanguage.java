package kirn.lang;

import com.intellij.lang.Language;

public final class KirnLanguage extends Language {
    public static final KirnLanguage INSTANCE = new KirnLanguage();
    private KirnLanguage() { super("Kirn"); }
}
