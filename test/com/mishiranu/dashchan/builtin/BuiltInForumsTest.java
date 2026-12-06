package com.mishiranu.dashchan.builtin;

import static org.junit.Assert.assertTrue;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Set;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import org.junit.Test;

// Checks the steps of "Adding or updating a forum" from extensions/README.md for every built-in forum.
// Unit tests run in the project directory, so the sources are read as files.
public class BuiltInForumsTest {
	private static String read(String path) throws IOException {
		return new String(Files.readAllBytes(new File(path).toPath()), StandardCharsets.UTF_8);
	}

	private static List<String> builtInExtensions() throws IOException {
		Matcher matcher = Pattern.compile("def builtInExtensions = \\[([^\\]]*)\\]").matcher(read("build.gradle"));
		assertTrue("builtInExtensions in build.gradle", matcher.find());
		List<String> names = new ArrayList<>();
		Matcher name = Pattern.compile("'(\\w+)'").matcher(matcher.group(1));
		while (name.find()) {
			names.add(name.group(1));
		}
		assertTrue(names.size() > 0);
		return names;
	}

	private static List<File> sources(File directory) {
		List<File> files = new ArrayList<>();
		File[] children = directory.listFiles();
		if (children != null) {
			for (File child : children) {
				if (child.isDirectory()) {
					files.addAll(sources(child));
				} else if (child.getName().endsWith(".java")) {
					files.add(child);
				}
			}
		}
		return files;
	}

	private static Set<String> matches(String text, String regex) {
		Set<String> values = new LinkedHashSet<>();
		Matcher matcher = Pattern.compile(regex).matcher(text);
		while (matcher.find()) {
			values.add(matcher.group(1));
		}
		return values;
	}

	@Test
	public void everyForumIsRegistered() throws IOException {
		String chanManager = read("src/chan/content/ChanManager.java");
		for (String name : builtInExtensions()) {
			assertTrue(name + " in BUILT_IN_CHANS", chanManager.contains("new BuiltInChan(\"" + name + "\""));
			assertTrue(name + " sources", new File("extensions/" + name + "/src").isDirectory());
		}
	}

	// Regression: beta.2ch.hk was a host of the forum but links to it were not opened by the client
	@Test
	public void everyHostIsInManifest() throws IOException {
		Set<String> manifestHosts = matches(read("AndroidManifest.xml"), "android:host=\"([^\"]+)\"");
		for (String name : builtInExtensions()) {
			for (File file : sources(new File("extensions/" + name + "/src"))) {
				if (file.getName().endsWith("ChanLocator.java")) {
					for (String host : matches(read(file.getPath()),
							"add(?:Convertable)?ChanHost\\(\"([^\"]+)\"\\)")) {
						assertTrue(host + " of " + name + " in AndroidManifest.xml", manifestHosts.contains(host));
					}
				}
			}
		}
	}

	@Test
	public void everyResourceIsMapped() throws IOException {
		for (String name : builtInExtensions()) {
			Set<String> used = new LinkedHashSet<>();
			for (File file : sources(new File("extensions/" + name + "/src"))) {
				used.addAll(matches(read(file.getPath()), "\\bR\\.(\\w+\\.\\w+)"));
			}
			if (used.isEmpty()) {
				continue;
			}
			File mapping = new File("extensions/support/src/com/mishiranu/dashchan/chan/" + name + "/R.java");
			assertTrue("R.java of " + name, mapping.isFile());
			String text = read(mapping.getPath());
			for (String resource : used) {
				String[] parts = resource.split("\\.");
				assertTrue(resource + " in R.java of " + name, text.contains("class " + parts[0] + " ")
						&& text.contains(" " + parts[1] + " = com.mishiranu.dashchan.R." + resource + ";"));
			}
		}
	}
}
