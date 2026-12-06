package com.mishiranu.dashchan.content.async;

import java.io.EOFException;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.RandomAccessFile;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * Downloads a file from the beginning to the end. When the connection fails, the download is continued from the
 * reached position with a range request instead of failing, so a connection reset in the middle of a large video
 * doesn't throw away the downloaded part.
 *
 * The class doesn't depend on Android and on the HTTP client: the whole algorithm is tested on a desktop JVM.
 */
final class ResumableDownload {
	// An attempt is successful when it brings at least this number of bytes
	static final long MIN_PROGRESS = 64 * 1024;
	// Unsuccessful attempts in a row after which the download fails
	static final int MAX_RETRIES = 4;
	// The same when nothing is downloaded yet: the server is probably unavailable at all
	static final int MAX_RETRIES_FROM_START = 2;
	private static final int[] RETRY_DELAYS = {300, 1000, 2000, 3000};

	private static final Pattern PATTERN_BYTES = Pattern.compile("bytes (\\d+)-(\\d+)/(\\d+)");

	/** Connection failure: the download may be continued. The cause is the error to show when attempts are over. */
	static final class ConnectionException extends Exception {
		ConnectionException(Throwable cause) {
			super(cause);
		}
	}

	/** An error which a new attempt can't fix. The cause is the error to show. */
	static final class FatalException extends Exception {
		FatalException(Throwable cause) {
			super(cause);
		}
	}

	interface Connection {
		/** Length of the response body or -1. */
		long getLength();

		/** Value of "Content-Range" header or null. */
		String getContentRange();

		InputStream open() throws ConnectionException, FatalException;

		/** Returns the exception to throw for an error of reading the response body. */
		ConnectionException onReadFailure(IOException exception) throws FatalException;

		void close();
	}

	interface Source {
		/** Requests the file from the given position, 0 means a request without a range. */
		Connection connect(long position) throws ConnectionException, FatalException;
	}

	interface Listener {
		/** Called once when the file is created, before the first byte is written. */
		void onStart(File file);

		void onProgress(long position, long total);

		boolean isCancelled();

		void sleep(int milliseconds) throws InterruptedException;
	}

	private ResumableDownload() {}

	/** Returns {first byte, last byte, total length} or null. */
	static long[] parseContentRange(String contentRange) {
		if (contentRange == null) {
			return null;
		}
		Matcher matcher = PATTERN_BYTES.matcher(contentRange.trim());
		if (!matcher.matches()) {
			return null;
		}
		try {
			return new long[] {Long.parseLong(matcher.group(1)), Long.parseLong(matcher.group(2)),
					Long.parseLong(matcher.group(3))};
		} catch (NumberFormatException e) {
			return null;
		}
	}

	/** The response to a range request must be exactly the rest of the same file. */
	static boolean isRestOfFile(String contentRange, long position, long total) {
		long[] range = parseContentRange(contentRange);
		return range != null && range[0] == position && range[1] + 1 == total && range[2] == total;
	}

	// How much earlier than requested a server may start a part of the file
	static final long MAX_PART_START_ADVANCE = 100000;

	/**
	 * A part requested from "requestedStart" may begin a little earlier (the extra bytes are written over the same
	 * bytes of the file), but not later: a gap would be left in the file.
	 */
	static boolean isAcceptablePartStart(long requestedStart, long responseStart) {
		return responseStart >= 0 && responseStart <= requestedStart
				&& requestedStart - responseStart <= MAX_PART_START_ADVANCE;
	}

	static int getRetryDelay(int failedAttempts) {
		return RETRY_DELAYS[Math.min(failedAttempts, RETRY_DELAYS.length - 1)];
	}

	static void download(Source source, File file, Listener listener) throws ConnectionException, FatalException {
		long position = 0;
		long total = -1;
		boolean started = false;
		int failedAttempts = 0;
		ConnectionException failure = null;
		byte[] buffer = new byte[8192];
		while (true) {
			long attemptPosition = position;
			try {
				Connection connection = source.connect(position);
				try {
					if (position > 0) {
						if (!isRestOfFile(connection.getContentRange(), position, total)) {
							// The server ignores ranges or the file has changed: show the error which stopped the download
							throw new FatalException(failure != null ? failure.getCause() : null);
						}
					} else {
						total = connection.getLength();
					}
					InputStream input = connection.open();
					try (RandomAccessFile output = new RandomAccessFile(file, "rw")) {
						if (!started) {
							started = true;
							listener.onStart(file);
						}
						output.seek(position);
						while (true) {
							int count;
							try {
								count = input.read(buffer);
							} catch (IOException e) {
								throw connection.onReadFailure(e);
							}
							if (count <= 0) {
								break;
							}
							output.write(buffer, 0, count);
							position += count;
							listener.onProgress(position, total);
						}
					} catch (IOException e) {
						// Only errors of the local file get here
						throw new FatalException(e);
					}
				} finally {
					connection.close();
				}
				if (total < 0 || position >= total) {
					return;
				}
				// The body is shorter than declared, but the connection was closed without an error
				failure = new ConnectionException(new EOFException("Unexpected end of stream"));
			} catch (ConnectionException e) {
				failure = e;
			}
			if (position - attemptPosition >= MIN_PROGRESS) {
				failedAttempts = 0;
			}
			// Without the total length it's not possible to check that the server continues the same file
			boolean resumable = position == 0 || total > 0;
			int maxRetries = position == 0 ? MAX_RETRIES_FROM_START : MAX_RETRIES;
			if (!resumable || failedAttempts >= maxRetries || listener.isCancelled()) {
				throw failure;
			}
			int delay = getRetryDelay(failedAttempts);
			failedAttempts++;
			try {
				listener.sleep(delay);
			} catch (InterruptedException e) {
				throw failure;
			}
			if (listener.isCancelled()) {
				throw failure;
			}
		}
	}
}
