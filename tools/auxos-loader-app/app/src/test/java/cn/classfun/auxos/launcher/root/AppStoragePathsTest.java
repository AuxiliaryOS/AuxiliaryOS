// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.root;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertThrows;
import static org.junit.Assume.assumeTrue;

import org.junit.Rule;
import org.junit.Test;
import org.junit.rules.TemporaryFolder;

import java.io.File;
import java.io.IOException;
import java.nio.file.Files;

public class AppStoragePathsTest {
    @Rule
    public final TemporaryFolder folder = new TemporaryFolder();

    @Test
    public void acceptsCanonicalPathsUnderAnAllowedDirectory() throws IOException {
        var image = new File(folder.newFolder("images"), "kernel");
        Files.write(image.toPath(), new byte[]{1});
        assertEquals(image.getCanonicalPath(), AppStoragePaths.inside(folder.getRoot(), image.getAbsolutePath(), "images"));
    }

    @Test
    public void rejectsDotDotThatEscapesTheAllowedDirectory() throws IOException {
        folder.newFolder("outside");
        var escaped = new File(folder.getRoot(), "images/../outside/kernel").getAbsolutePath();
        assertThrows(SecurityException.class, () -> AppStoragePaths.inside(folder.getRoot(), escaped, "images"));
    }

    @Test
    public void rejectsRelativePaths() {
        assertThrows(SecurityException.class, () -> AppStoragePaths.inside(folder.getRoot(), "images/kernel", "images"));
    }

    @Test
    public void rejectsSymlinksThatResolveOutsideTheAllowedDirectory() throws IOException {
        var target = new File(folder.newFolder("outside"), "kernel");
        Files.write(target.toPath(), new byte[]{1});
        var link = new File(folder.newFolder("images"), "kernel");
        Files.createSymbolicLink(link.toPath(), target.toPath());
        // as on Android; older JDKs on Windows leave a link as it is
        assumeTrue(link.getCanonicalPath().equals(target.getCanonicalPath()));
        assertThrows(SecurityException.class, () -> AppStoragePaths.inside(folder.getRoot(), link.getAbsolutePath(), "images"));
    }
}
