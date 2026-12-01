package dev.oreo;
import org.junit.Test;
import java.util.Map;
import java.util.List;
import static org.junit.Assert.*;

public class SystemYamlTest {
    @Test public void normalizesNumericKeys() {
        Map<?, ?> root = (Map<?, ?>) SystemYaml.parse("days:\n  24:\n    - name: Gift\n      chance: 100\n");
        Map<?, ?> days = (Map<?, ?>) root.get("days");
        Map<?, ?> gift = (Map<?, ?>) ((List<?>) days.get("24")).get(0);
        assertEquals("Gift", gift.get("name"));
        assertEquals(100, gift.get("chance"));
    }
    @Test public void rejectsDuplicateKeys() {
        assertThrows(RuntimeException.class, () -> SystemYaml.parse("a: 1\na: 2\n"));
        assertThrows(RuntimeException.class, () -> SystemYaml.parse("1: a\n'1': b\n"));
    }
    @Test public void rejectsUnsafeTags() {
        assertThrows(RuntimeException.class, () -> SystemYaml.parse("!!java.net.URL ['https://example.org']"));
    }
}
