package com.mishiranu.dashchan.chan.endchan;

import java.text.ParseException;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;
import java.util.TimeZone;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import org.json.JSONObject;

// Parsing rules of LynxChan responses which don't depend on Android: they are covered by unit tests,
// see test/com/mishiranu/dashchan/chan/endchan.
final class EndchanParsing {
	private EndchanParsing() {}

	// LynxChan sends "creation" as "2026-12-01T15:34:00.000Z". The hours are 0-23: "hh" (1-12) turned 12:xx into 00:xx.
	// SimpleDateFormat is not thread-safe and threads of several boards are loaded in parallel.
	private static final ThreadLocal<SimpleDateFormat> DATE_FORMAT = new ThreadLocal<SimpleDateFormat>() {
		@Override
		protected SimpleDateFormat initialValue() {
			SimpleDateFormat dateFormat = new SimpleDateFormat("yyyy-MM-dd'T'HH:mm:ss.SSS'Z'", Locale.US);
			dateFormat.setTimeZone(TimeZone.getTimeZone("UTC"));
			dateFormat.setLenient(false);
			return dateFormat;
		}
	};

	static long parseTimestamp(String value) throws ParseException {
		Date date = DATE_FORMAT.get().parse(value);
		if (date == null) {
			throw new ParseException(value, 0);
		}
		return date.getTime();
	}

	// Current LynxChan writes "omittedPosts" and "omittedFiles", old versions had a typo: "ommitedPosts".
	// Only the typo was read before, so Endchan threads always showed the number of the visible replies (5).
	static int optOmitted(JSONObject jsonObject, String what) {
		int value = jsonObject.optInt("omitted" + what, -1);
		if (value < 0) {
			value = jsonObject.optInt("ommited" + what, 0);
		}
		return Math.max(0, value);
	}

	// Number of posts in the thread including the original post, as Posts.addPostsCount expects.
	// A page (N.json) has the last posts and the number of omitted ones. A catalog item has no posts,
	// but "postCount" is the number of replies (absent when there are none).
	static int getPostsCount(JSONObject threadObject, int loadedPosts, boolean catalog) {
		if (catalog) {
			return Math.max(0, threadObject.optInt("postCount", 0)) + 1;
		}
		return optOmitted(threadObject, "Posts") + loadedPosts;
	}

	// Number of files in the thread for a page (N.json): omitted files and files of the loaded posts.
	static int getFilesCount(JSONObject threadObject, int loadedFiles) {
		return optOmitted(threadObject, "Files") + loadedFiles;
	}

	private static final Pattern PATTERN_BROKEN_LINK = Pattern.compile("(<a [^>]*?href=\"/([^/\"]+)/res/)" +
			"(\\d+)(\\.html#\\3\")");

	// LynxChan links a quote of a post from the same thread as /board/res/POST.html#POST. The thread part is replaced
	// with the number of the current thread. Links to other boards (>>>/board/123) are left as they are: their thread
	// is unknown. For the original post the thread number is the number of the post itself (it was "null" before).
	static String fixBrokenLinks(String comment, String boardName, String threadNumber) {
		if (comment == null || threadNumber == null) {
			return comment;
		}
		Matcher matcher = PATTERN_BROKEN_LINK.matcher(comment);
		StringBuffer buffer = null;
		while (matcher.find()) {
			if (buffer == null) {
				buffer = new StringBuffer(comment.length());
			}
			String replacement = boardName != null && boardName.equals(matcher.group(2))
					? matcher.group(1) + threadNumber + matcher.group(4) : matcher.group();
			matcher.appendReplacement(buffer, Matcher.quoteReplacement(replacement));
		}
		if (buffer == null) {
			return comment;
		}
		matcher.appendTail(buffer);
		return buffer.toString();
	}

	// Name of a flag from the name of its file: "ru.png" -> "ru".
	static String flagNameFromFileName(String fileName) {
		if (fileName == null) {
			return null;
		}
		int index = fileName.indexOf('.');
		return (index >= 0 ? fileName.substring(0, index) : fileName).toLowerCase(Locale.US);
	}

	static void readFully(java.io.InputStream inputStream, byte[] bytes) throws java.io.IOException {
		int offset = 0;
		while (offset < bytes.length) {
			int count = inputStream.read(bytes, offset, bytes.length - offset);
			if (count < 0) {
				throw new java.io.EOFException("File is shorter than its size: " + offset + " of " + bytes.length);
			}
			offset += count;
		}
	}

	// Overboards show the latest threads of all boards, each thread keeps its own board in "boardUri"
	static final String[] OVERBOARDS = {"overboard", "overboard_sfw"};

	static boolean isOverboard(String boardName) {
		for (String overboard : OVERBOARDS) {
			if (overboard.equals(boardName)) {
				return true;
			}
		}
		return false;
	}

	static String getOverboardTitle(String boardName) {
		return "overboard_sfw".equals(boardName) ? "Overboard (SFW)" : "Overboard";
	}

	// Real boards of the threads shown on overboards: a thread opened from an overboard is redirected to its board.
	static final class OverboardThreads {
		private final java.util.LinkedHashMap<String, String> boards;

		OverboardThreads(int maxCount) {
			boards = new java.util.LinkedHashMap<String, String>(16, 0.75f, true) {
				@Override
				protected boolean removeEldestEntry(java.util.Map.Entry<String, String> eldest) {
					return size() > maxCount;
				}
			};
		}

		synchronized void put(String overboard, String threadNumber, String boardName) {
			if (threadNumber != null && boardName != null && !boardName.isEmpty() && !isOverboard(boardName)) {
				boards.put(overboard + "/" + threadNumber, boardName);
			}
		}

		synchronized String get(String overboard, String threadNumber) {
			return boards.get(overboard + "/" + threadNumber);
		}

		// Lines "overboard/thread=board" from the oldest to the newest, kept in the forum settings between launches
		synchronized String serialize() {
			StringBuilder builder = new StringBuilder();
			for (java.util.Map.Entry<String, String> entry : boards.entrySet()) {
				if (builder.length() > 0) {
					builder.append('\n');
				}
				builder.append(entry.getKey()).append('=').append(entry.getValue());
			}
			return builder.toString();
		}

		synchronized void deserialize(String data) {
			if (data == null) {
				return;
			}
			for (String line : data.split("\n")) {
				int slash = line.indexOf('/');
				int equals = line.indexOf('=');
				if (slash > 0 && equals > slash + 1 && equals < line.length() - 1) {
					String overboard = line.substring(0, slash);
					String threadNumber = line.substring(slash + 1, equals);
					// Newer entries read before have the priority over the stored ones
					if (isOverboard(overboard) && !boards.containsKey(overboard + "/" + threadNumber)) {
						put(overboard, threadNumber, line.substring(equals + 1));
					}
				}
			}
		}
	}
}
