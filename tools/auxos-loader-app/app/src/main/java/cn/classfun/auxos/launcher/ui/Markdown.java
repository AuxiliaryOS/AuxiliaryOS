// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.ui;

import android.net.Uri;
import android.widget.TextView;

import androidx.annotation.NonNull;

import java.util.function.Consumer;

import io.noties.markwon.AbstractMarkwonPlugin;
import io.noties.markwon.Markwon;
import io.noties.markwon.MarkwonConfiguration;
import io.noties.markwon.SoftBreakAddsNewLinePlugin;
import io.noties.markwon.ext.strikethrough.StrikethroughPlugin;
import io.noties.markwon.ext.tables.TablePlugin;

/** Markdown in a text view: headings, lists, code, tables and links. Pictures and HTML are left out. */
public final class Markdown {
    private Markdown() {
    }

    /** `open` gets the links that were touched, of the web only. */
    public static void show(@NonNull TextView view, @NonNull String text, @NonNull Consumer<String> open) {
        Markwon.builder(view.getContext())
            .usePlugin(SoftBreakAddsNewLinePlugin.create())
            .usePlugin(StrikethroughPlugin.create())
            .usePlugin(TablePlugin.create(view.getContext()))
            .usePlugin(new AbstractMarkwonPlugin() {
                @Override
                public void configureConfiguration(@NonNull MarkwonConfiguration.Builder builder) {
                    builder.linkResolver((touched, link) -> {
                        var scheme = Uri.parse(link).getScheme();
                        if ("https".equalsIgnoreCase(scheme) || "http".equalsIgnoreCase(scheme)) open.accept(link);
                    });
                }
            })
            .build().setMarkdown(view, text);
    }
}
