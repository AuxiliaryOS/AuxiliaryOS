// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.data;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertThrows;

import org.json.JSONException;
import org.json.JSONObject;
import org.junit.Test;

import java.util.List;
import java.util.Locale;

public class UpdateCheckTest {
    private static final String LIST = "{\"1\":\"changelogs/1.md\",\"2\":\"changelogs/2.md\",\"10\":\"changelogs/10.md\",\"3\":\"changelogs/3.md\"}";

    @Test
    public void allVersionsAfterThisOneAreRead() throws JSONException {
        assertEquals(List.of("changelogs/3.md", "changelogs/2.md"), UpdateCheck.since(LIST, 1, 3));
        assertEquals(List.of("changelogs/10.md", "changelogs/3.md", "changelogs/2.md", "changelogs/1.md"), UpdateCheck.since(LIST, 0, 10));
        assertEquals(List.of(), UpdateCheck.since(LIST, 10, 10));
    }

    @Test
    public void aVersionThatIsNotOutYetIsLeftOut() throws JSONException {
        assertEquals(List.of("changelogs/3.md"), UpdateCheck.since(LIST, 2, 9));
    }

    @Test
    public void theListIsTheOneInTheLanguageOfTheUser() throws JSONException {
        var lists = new JSONObject("{\"en\":\"changelogs.en.json\",\"zh\":\"changelogs.zh.json\"}");
        for (var tag : new String[]{"zh-CN", "zh-Hans-CN", "zh-TW", "zh"})
            assertEquals(tag, "changelogs.zh.json", UpdateCheck.inLanguage(lists, Locale.forLanguageTag(tag)));
        for (var tag : new String[]{"en-US", "en", "ar", "ja-JP"})
            assertEquals(tag, "changelogs.en.json", UpdateCheck.inLanguage(lists, Locale.forLanguageTag(tag)));
        lists.put("zh-TW", "changelogs.zh-TW.json");
        assertEquals("changelogs.zh-TW.json", UpdateCheck.inLanguage(lists, Locale.forLanguageTag("zh-Hant-TW")));
        assertEquals("", UpdateCheck.inLanguage(null, Locale.ENGLISH));
    }

    @Test
    public void whatIsNoVersionIsPassedOver() throws JSONException {
        assertEquals(List.of("changelogs/2.md"), UpdateCheck.since("{\"next\":\"a.md\",\"2\":\" changelogs/2.md \",\"3\":4,\"5\":\"\",\"99999999999\":\"b.md\"}", 0, 9));
        assertThrows(JSONException.class, () -> UpdateCheck.since("[1]", 0, 9));
    }
}
