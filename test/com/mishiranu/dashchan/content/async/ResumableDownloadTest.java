package com.mishiranu.dashchan.content.async;

import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

public class ResumableDownloadTest {
	@Test
	public void partStartingAtRequestedPosition() {
		assertTrue(ResumableDownload.isAcceptablePartStart(500000, 500000));
	}

	@Test
	public void partStartingALittleEarlier() {
		assertTrue(ResumableDownload.isAcceptablePartStart(500000, 400000));
	}

	// Regression: the condition was inverted, a part starting later than requested was accepted
	// and written from the requested position, so the bytes were shifted and a gap was left
	@Test
	public void partStartingLaterIsRejected() {
		assertFalse(ResumableDownload.isAcceptablePartStart(500000, 500001));
		assertFalse(ResumableDownload.isAcceptablePartStart(500000, 590000));
	}

	@Test
	public void partStartingMuchEarlierIsRejected() {
		assertFalse(ResumableDownload.isAcceptablePartStart(500000, 0));
		assertFalse(ResumableDownload.isAcceptablePartStart(500000, 399999));
	}

	@Test
	public void restOfFile() {
		assertTrue(ResumableDownload.isRestOfFile("bytes 100-999/1000", 100, 1000));
		assertFalse(ResumableDownload.isRestOfFile("bytes 0-999/1000", 100, 1000));
		assertFalse(ResumableDownload.isRestOfFile("bytes 100-999/2000", 100, 1000));
		assertFalse(ResumableDownload.isRestOfFile(null, 100, 1000));
	}
}
