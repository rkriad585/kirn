package kirn.lang;

import com.intellij.openapi.fileTypes.FileTypeConsumer;
import com.intellij.openapi.fileTypes.FileTypeFactory;

public final class KirnFileTypeFactory extends FileTypeFactory {
    @Override public void createFileTypes(FileTypeConsumer consumer) {
        consumer.consume(KirnFileType.INSTANCE, "kn");
    }
}
