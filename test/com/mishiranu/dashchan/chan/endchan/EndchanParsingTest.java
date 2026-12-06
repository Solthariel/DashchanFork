package com.mishiranu.dashchan.chan.endchan;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;
import static org.junit.Assert.fail;

import java.io.ByteArrayInputStream;
import java.io.EOFException;
import java.io.FilterInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.Arrays;
import org.json.JSONObject;
import org.junit.Test;

public class EndchanParsingTest {
	// Thread from https://endchan.net/operate/1.json: 5 replies are shown, 121 are omitted
	@Test
	public void postsCountOfPageUsesOmittedPosts() throws Exception {
		JSONObject thread = new JSONObject().put("threadId", 27935).put("omittedPosts", 121).put("omittedFiles", 46);
		// The original post and 5 replies are loaded
		assertEquals(127, EndchanParsing.getPostsCount(thread, 6, false));
	}

	// Regression: only "ommitedPosts" (typo of old LynxChan) was read, so every thread showed "5 replies"
	@Test
	public void postsCountIsNotTheNumberOfLoadedPosts() throws Exception {
		JSONObject thread = new JSONObject().put("omittedPosts", 689);
		assertEquals(695, EndchanParsing.getPostsCount(thread, 6, false));
	}

	@Test
	public void postsCountReadsOldSpelling() throws Exception {
		JSONObject thread = new JSONObject().put("ommitedPosts", 10);
		assertEquals(16, EndchanParsing.getPostsCount(thread, 6, false));
	}

	@Test
	public void postsCountWithoutOmittedPosts() throws Exception {
		// Thread 29473 has the original post and one reply, nothing is omitted
		assertEquals(2, EndchanParsing.getPostsCount(new JSONObject(), 2, false));
	}

	// Catalog item 27935 of https://endchan.net/operate/catalog.json: "postCount" is the number of replies
	@Test
	public void postsCountOfCatalogUsesPostCount() throws Exception {
		JSONObject item = new JSONObject().put("threadId", 27935).put("postCount", 126);
		assertEquals(127, EndchanParsing.getPostsCount(item, 1, true));
	}

	@Test
	public void postsCountOfCatalogWithoutReplies() throws Exception {
		assertEquals(1, EndchanParsing.getPostsCount(new JSONObject().put("threadId", 30432), 1, true));
	}

	@Test
	public void filesCountUsesOmittedFiles() throws Exception {
		JSONObject thread = new JSONObject().put("omittedFiles", 46);
		assertEquals(49, EndchanParsing.getFilesCount(thread, 3));
		assertEquals(3, EndchanParsing.getFilesCount(new JSONObject(), 3));
		assertEquals(4, EndchanParsing.getFilesCount(new JSONObject().put("ommitedFiles", 1), 3));
	}

	// Regression: "hh" parsed 12:xx as 00:xx, posts made from 12:00 to 12:59 UTC were 12 hours older
	@Test
	public void timestampAtNoon() throws Exception {
		assertEquals(1764592440000L, EndchanParsing.parseTimestamp("2025-12-01T12:34:00.000Z"));
	}

	@Test
	public void timestampAfternoonAndMidnight() throws Exception {
		assertEquals(1764603240000L, EndchanParsing.parseTimestamp("2025-12-01T15:34:00.000Z"));
		assertEquals(1764547200000L, EndchanParsing.parseTimestamp("2025-12-01T00:00:00.000Z"));
	}

	@Test
	public void timestampIsParsedInParallel() throws Exception {
		Thread[] threads = new Thread[8];
		Throwable[] errors = new Throwable[threads.length];
		for (int i = 0; i < threads.length; i++) {
			int index = i;
			threads[i] = new Thread(() -> {
				try {
					for (int j = 0; j < 2000; j++) {
						long expected = 1764547200000L + (index * 3600L + j % 60) * 1000L;
						String value = String.format(java.util.Locale.US, "2025-12-01T%02d:00:%02d.000Z",
								index, j % 60);
						if (EndchanParsing.parseTimestamp(value) != expected) {
							throw new AssertionError(value);
						}
					}
				} catch (Throwable t) {
					errors[index] = t;
				}
			});
			threads[i].start();
		}
		for (Thread thread : threads) {
			thread.join();
		}
		for (Throwable error : errors) {
			if (error != null) {
				throw new AssertionError(error);
			}
		}
	}

	// Regression: the thread number of the original post was null, its links became /board/res/null.html
	@Test
	public void brokenLinkOfOriginalPost() {
		String comment = "<a class=\"quoteLink\" href=\"/operate/res/30448.html#30448\">&gt;&gt;30448</a>";
		assertEquals("<a class=\"quoteLink\" href=\"/operate/res/11813.html#30448\">&gt;&gt;30448</a>",
				EndchanParsing.fixBrokenLinks(comment, "operate", "11813"));
	}

	@Test
	public void linkToOtherBoardIsNotChanged() {
		String comment = "<a class=\"quoteLink\" href=\"/polru/res/927527.html#927527\">&gt;&gt;&gt;/polru/927527</a>";
		assertEquals(comment, EndchanParsing.fixBrokenLinks(comment, "operate", "11764"));
	}

	@Test
	public void correctLinkIsNotChanged() {
		String comment = "<a class=\"quoteLink\" href=\"/operate/res/11764.html#30471\">&gt;&gt;30471</a>";
		assertEquals(comment, EndchanParsing.fixBrokenLinks(comment, "operate", "11764"));
		assertNull(EndchanParsing.fixBrokenLinks(null, "operate", "11764"));
	}

	@Test
	public void replacementWithDollarSign() {
		String comment = "$1 <a href=\"/b/res/5.html#5\">&gt;&gt;5</a> \\";
		assertEquals("$1 <a href=\"/b/res/3.html#5\">&gt;&gt;5</a> \\", EndchanParsing.fixBrokenLinks(comment, "b", "3"));
	}

	// Regression: a flag file without an extension threw StringIndexOutOfBoundsException and broke the page
	@Test
	public void flagName() {
		assertEquals("ru", EndchanParsing.flagNameFromFileName("RU.png"));
		assertEquals("ru", EndchanParsing.flagNameFromFileName("ru"));
		assertNull(EndchanParsing.flagNameFromFileName(null));
	}

	// Regression: one read() could return a part of the file, the rest of the upload was zeros
	@Test
	public void readFullyReadsAllChunks() throws Exception {
		byte[] data = new byte[20000];
		for (int i = 0; i < data.length; i++) {
			data[i] = (byte) (i * 31 + 7);
		}
		InputStream chunked = new FilterInputStream(new ByteArrayInputStream(data)) {
			@Override
			public int read(byte[] b, int off, int len) throws IOException {
				return super.read(b, off, Math.min(len, 1000));
			}

			@Override
			public int read(byte[] b) throws IOException {
				return read(b, 0, b.length);
			}
		};
		byte[] bytes = new byte[data.length];
		EndchanParsing.readFully(chunked, bytes);
		assertEquals(true, Arrays.equals(data, bytes));
	}

	@Test
	public void readFullyFailsOnShortFile() throws Exception {
		try {
			EndchanParsing.readFully(new ByteArrayInputStream(new byte[10]), new byte[11]);
			fail();
		} catch (EOFException e) {
			// Expected
		}
	}

	@Test
	public void overboardsAreRecognized() {
		assertTrue(EndchanParsing.isOverboard("overboard"));
		assertTrue(EndchanParsing.isOverboard("overboard_sfw"));
		assertFalse(EndchanParsing.isOverboard("rus"));
		assertFalse(EndchanParsing.isOverboard(null));
	}

	// A thread opened from an overboard must be redirected to its own board, not to "overboard/res/N"
	@Test
	public void overboardThreadKeepsItsBoard() {
		EndchanParsing.OverboardThreads threads = new EndchanParsing.OverboardThreads(10);
		threads.put("overboard", "177285", "kanojo");
		threads.put("overboard_sfw", "177285", "kanojo_sfw");
		assertEquals("kanojo", threads.get("overboard", "177285"));
		assertEquals("kanojo_sfw", threads.get("overboard_sfw", "177285"));
		assertNull(threads.get("overboard", "1"));
	}

	@Test
	public void overboardThreadWithoutBoardIsNotStored() {
		EndchanParsing.OverboardThreads threads = new EndchanParsing.OverboardThreads(10);
		threads.put("overboard", "1", null);
		threads.put("overboard", "2", "");
		threads.put("overboard", "3", "overboard");
		assertNull(threads.get("overboard", "1"));
		assertNull(threads.get("overboard", "2"));
		assertNull(threads.get("overboard", "3"));
	}

	@Test
	public void overboardThreadsAreLimited() {
		EndchanParsing.OverboardThreads threads = new EndchanParsing.OverboardThreads(2);
		threads.put("overboard", "1", "a");
		threads.put("overboard", "2", "b");
		threads.put("overboard", "3", "c");
		assertNull(threads.get("overboard", "1"));
		assertEquals("c", threads.get("overboard", "3"));
	}

	// Threads of an overboard opened from the cache after a restart must still find their boards
	@Test
	public void overboardThreadsSurviveRestart() {
		EndchanParsing.OverboardThreads threads = new EndchanParsing.OverboardThreads(10);
		threads.put("overboard", "177285", "kanojo");
		threads.put("overboard_sfw", "36537", "freekukuku");
		EndchanParsing.OverboardThreads restored = new EndchanParsing.OverboardThreads(10);
		restored.deserialize(threads.serialize());
		assertEquals("kanojo", restored.get("overboard", "177285"));
		assertEquals("freekukuku", restored.get("overboard_sfw", "36537"));
	}

	@Test
	public void brokenStoredOverboardThreadsAreIgnored() {
		EndchanParsing.OverboardThreads threads = new EndchanParsing.OverboardThreads(10);
		threads.deserialize("garbage\n=x\noverboard/=x\noverboard/1=\nrus/2=b\noverboard/3=c");
		threads.deserialize(null);
		assertNull(threads.get("overboard", "1"));
		assertNull(threads.get("rus", "2"));
		assertEquals("c", threads.get("overboard", "3"));
	}

	@Test
	public void freshOverboardThreadsWinOverStored() {
		EndchanParsing.OverboardThreads threads = new EndchanParsing.OverboardThreads(10);
		threads.put("overboard", "1", "fresh");
		threads.deserialize("overboard/1=stored");
		assertEquals("fresh", threads.get("overboard", "1"));
	}
}
