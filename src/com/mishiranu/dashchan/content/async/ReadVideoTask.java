package com.mishiranu.dashchan.content.async;

import android.net.Uri;
import android.util.Log;
import chan.content.Chan;
import chan.content.ChanPerformer;
import chan.content.ExtensionException;
import chan.content.InvalidResponseException;
import chan.http.HttpClient;
import chan.http.HttpException;
import chan.http.HttpHolder;
import chan.http.HttpResponse;
import com.mishiranu.dashchan.content.CacheManager;
import com.mishiranu.dashchan.content.model.ErrorItem;
import com.mishiranu.dashchan.util.ConcurrentUtils;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.RandomAccessFile;
import java.util.List;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

public class ReadVideoTask extends HttpHolderTask<long[], Boolean> {
	private static final int CONNECT_TIMEOUT = 15000;
	private static final int READ_TIMEOUT = 15000;

	private static final Pattern PATTERN_BYTES = Pattern.compile("bytes (\\d+)-(\\d+)/(\\d+)");

	private final Callback callback;
	private final Chan chan;
	private final Uri uri;
	private final long start;
	// Position of the first byte of the received part, it's written by the task thread and read by the main thread
	private volatile long partStart;
	private final File file;
	private final File partialFile;

	private ErrorItem errorItem;
	private boolean disallowRangeRequests;

	public interface Callback {
		void onReadVideoInit(File partialFile);
		void onReadVideoProgressUpdate(long progress, long progressMax);
		void onReadVideoRangeUpdate(long start, long end);
		void onReadVideoSuccess(boolean partial, File file);
		void onReadVideoFail(boolean partial, ErrorItem errorItem, boolean disallowRangeRequests);
	}

	private final TimedProgressHandler progressHandler = new TimedProgressHandler() {
		@Override
		public void onProgressChange(long progress, long progressMax) {
			notifyProgress(new long[] {progress, progressMax});
		}
	};

	public ReadVideoTask(Callback callback, Chan chan, Uri uri, long start) {
		super(chan);
		this.callback = callback;
		this.chan = chan;
		this.uri = uri;
		this.start = start;
		this.partStart = start;
		file = CacheManager.getInstance().getMediaFile(uri, false);
		partialFile = CacheManager.getInstance().getPartialMediaFile(uri);
	}

	@Override
	protected Boolean run(HttpHolder holder) {
		if (file == null || partialFile == null) {
			errorItem = new ErrorItem(ErrorItem.Type.NO_ACCESS_TO_MEMORY);
			return false;
		}
		return start > 0 ? readPart(holder) : readFile(holder);
	}

	// Downloads the whole file. The download is continued from the reached position when the connection fails,
	// see ResumableDownload.
	private boolean readFile(HttpHolder holder) {
		boolean success = false;
		try {
			ResumableDownload.download(new Source(holder), partialFile, listener);
			success = true;
			return true;
		} catch (ResumableDownload.ConnectionException | ResumableDownload.FatalException e) {
			errorItem = toErrorItem(e.getCause());
			return false;
		} finally {
			file.delete();
			if (success) {
				partialFile.renameTo(file);
			} else {
				partialFile.delete();
			}
			CacheManager.getInstance().handleDownloadedFile(partialFile, false);
			CacheManager.getInstance().handleDownloadedFile(file, success);
			if (chan.name != null) {
				chan.configuration.commit();
			}
		}
	}

	// Downloads the file from the given position to the end: the player needs this part before the whole file
	// is downloaded (seeking, index at the end of the file)
	private boolean readPart(HttpHolder holder) {
		try {
			ChanPerformer.ReadContentResult result = chan.performer.safe()
					.onReadContent(new ChanPerformer.ReadContentData(uri,
							CONNECT_TIMEOUT, READ_TIMEOUT, holder, start, -1));
			HttpResponse response = result != null ? result.response : null;
			if (response == null) {
				errorItem = new ErrorItem(ErrorItem.Type.DOWNLOAD);
				return false;
			}
			// The connection is released on every return, the early ones for an invalid range kept it open before
			try {
				List<String> headers = response.getHeaderFields().get("Content-Range");
				if (headers == null || headers.size() != 1) {
					Log.e("ReadVideoTask", "Not a partial response");
					errorItem = new ErrorItem(ErrorItem.Type.INVALID_RESPONSE);
					disallowRangeRequests = true;
					return false;
				}
				String contentRange = headers.get(0);
				Matcher matcher = PATTERN_BYTES.matcher(contentRange);
				if (!matcher.matches()) {
					Log.e("ReadVideoTask", "Invalid header: " + contentRange);
					errorItem = new ErrorItem(ErrorItem.Type.INVALID_RESPONSE);
					disallowRangeRequests = true;
					return false;
				}
				long responseStart = Long.parseLong(matcher.group(1));
				long responseEnd = Long.parseLong(matcher.group(2)) + 1;
				long responseTotal = Long.parseLong(matcher.group(3));
				if (responseEnd <= responseStart || responseTotal != responseEnd) {
					Log.e("ReadVideoTask", "Invalid header data range");
					errorItem = new ErrorItem(ErrorItem.Type.INVALID_RESPONSE);
					return false;
				}
				// The server may start the part a little earlier than requested, but never later: the condition was
				// inverted and a part which started later was accepted and written at the wrong position
				if (!ResumableDownload.isAcceptablePartStart(start, responseStart)) {
					Log.e("ReadVideoTask", "Invalid data range start");
					errorItem = new ErrorItem(ErrorItem.Type.INVALID_RESPONSE);
					return false;
				}
				try (InputStream input = response.open();
						RandomAccessFile file = new RandomAccessFile(partialFile, "rw")) {
					// The first byte of the response is the byte "responseStart" of the file, not "start"
					partStart = responseStart;
					file.seek(responseStart);
					int count;
					long read = 0;
					byte[] buffer = new byte[8192];
					while ((count = input.read(buffer)) > 0) {
						file.write(buffer, 0, count);
						read += count;
						notifyProgress(new long[] {read});
					}
				} catch (IOException e) {
					ErrorItem.Type errorType = ReadFileTask.getErrorTypeFromExceptionAndHandle(e);
					if (errorType != null) {
						errorItem = new ErrorItem(errorType);
						return false;
					} else {
						throw response.fail(e);
					}
				}
				return true;
			} finally {
				response.cleanupAndDisconnect();
			}
		} catch (ExtensionException | HttpException | InvalidResponseException e) {
			errorItem = e.getErrorItemAndHandle();
			return false;
		}
	}

	private static ErrorItem toErrorItem(Throwable cause) {
		if (cause instanceof ErrorItem.Holder) {
			return ((ErrorItem.Holder) cause).getErrorItemAndHandle();
		} else if (cause instanceof IOException) {
			ErrorItem.Type errorType = ReadFileTask.getErrorTypeFromExceptionAndHandle((IOException) cause);
			return errorType != null ? new ErrorItem(errorType)
					: HttpClient.transformIOException((IOException) cause).getErrorItemAndHandle();
		} else {
			return new ErrorItem(ErrorItem.Type.UNKNOWN);
		}
	}

	// Only a failure of the connection is worth a new attempt, unlike HTTP errors and cancellation
	private static ResumableDownload.ConnectionException toDownloadException(HttpException exception)
			throws ResumableDownload.FatalException {
		if (exception.isSocketException()) {
			return new ResumableDownload.ConnectionException(exception);
		} else {
			throw new ResumableDownload.FatalException(exception);
		}
	}

	private final class Source implements ResumableDownload.Source {
		private final HttpHolder holder;

		public Source(HttpHolder holder) {
			this.holder = holder;
		}

		@Override
		public ResumableDownload.Connection connect(long position)
				throws ResumableDownload.ConnectionException, ResumableDownload.FatalException {
			HttpResponse response;
			try {
				ChanPerformer.ReadContentResult result = chan.performer.safe()
						.onReadContent(new ChanPerformer.ReadContentData(uri,
								CONNECT_TIMEOUT, READ_TIMEOUT, holder, position > 0 ? position : -1, -1));
				response = result != null ? result.response : null;
			} catch (HttpException e) {
				throw toDownloadException(e);
			} catch (ExtensionException | InvalidResponseException e) {
				throw new ResumableDownload.FatalException(e);
			}
			if (response == null) {
				throw new ResumableDownload.FatalException(new HttpException(ErrorItem.Type.DOWNLOAD, false, false));
			}
			return new ResponseConnection(response);
		}
	}

	private static final class ResponseConnection implements ResumableDownload.Connection {
		private final HttpResponse response;

		public ResponseConnection(HttpResponse response) {
			this.response = response;
		}

		@Override
		public long getLength() {
			return response.getLength();
		}

		@Override
		public String getContentRange() {
			List<String> headers = response.getHeaderFields().get("Content-Range");
			return headers != null && headers.size() == 1 ? headers.get(0) : null;
		}

		@Override
		public InputStream open() throws ResumableDownload.ConnectionException, ResumableDownload.FatalException {
			try {
				return response.open();
			} catch (HttpException e) {
				throw toDownloadException(e);
			}
		}

		@Override
		public ResumableDownload.ConnectionException onReadFailure(IOException exception)
				throws ResumableDownload.FatalException {
			return toDownloadException(response.fail(exception));
		}

		@Override
		public void close() {
			response.cleanupAndDisconnect();
		}
	}

	private final ResumableDownload.Listener listener = new ResumableDownload.Listener() {
		@Override
		public void onStart(File downloadFile) {
			ConcurrentUtils.mainGet(() -> {
				callback.onReadVideoInit(downloadFile);
				return null;
			});
		}

		@Override
		public void onProgress(long position, long total) {
			progressHandler.setInputProgressMax(total);
			progressHandler.updateProgress(position);
		}

		@Override
		public boolean isCancelled() {
			return ReadVideoTask.this.isCancelled();
		}

		@Override
		public void sleep(int milliseconds) throws InterruptedException {
			Thread.sleep(milliseconds);
		}
	};

	@Override
	protected void onProgress(long[] values) {
		if (start > 0) {
			callback.onReadVideoRangeUpdate(partStart, partStart + values[0]);
		} else {
			callback.onReadVideoProgressUpdate(values[0], values[1]);
		}
	}

	@Override
	protected void onComplete(Boolean success) {
		if (success) {
			callback.onReadVideoSuccess(start > 0, file);
		} else {
			callback.onReadVideoFail(start > 0, errorItem, disallowRangeRequests);
		}
	}

	public boolean isError() {
		return errorItem != null;
	}
}
