package kirn.lang;

import com.intellij.openapi.fileTypes.LanguageFileType;
import org.jetbrains.annotations.NotNull;

public final class KirnFileType extends LanguageFileType {
    public static final KirnFileType INSTANCE = new KirnFileType();

    private KirnFileType() { super(KirnLanguage.INSTANCE); }

    @Override public @NotNull String getName() { return "Kirn"; }
    @Override public @NotNull String getDescription() { return "Kirn source file"; }
    @Override public @NotNull String getDefaultExtension() { return "kn"; }
    @Override public javax.swing.Icon getIcon() { return null; }
}
