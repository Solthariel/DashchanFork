package com.mishiranu.dashchan.content.async;

import android.content.res.AssetManager;
import android.os.Parcel;
import android.os.Parcelable;
import android.util.Pair;
import chan.util.StringUtils;
import com.mishiranu.dashchan.content.MainApplication;
import com.mishiranu.dashchan.content.model.ErrorItem;
import java.io.ByteArrayOutputStream;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.io.InputStream;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.TreeMap;
import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

public class ReadChangelogTask extends ExecutorTask<Void, Pair<ErrorItem, List<ReadChangelogTask.Entry>>> {

	private static final String PREFIX_EXPERIMENTAL_VERSION = "3.1.4-experimental-";

	public interface Callback {
		void onReadChangelogComplete(List<Entry> entries, ErrorItem errorItem);
	}

	public static class Entry implements Parcelable {
		public static class Version {
			public final String name;
			public final String date;

			public Version(String name, String date) {
				this.name = name;
				this.date = date;
			}

			// "3.1.2" -> "3.1", "3.1.4-experimental-1.6.2" -> "3.1.4-experimental-1.6".
			// The prefix of experimental versions is kept: a version and its patch versions get into the same
			// group, and the header of the group shows the full name instead of a bare "1.6".
			public String getMajorMinor() {
				String prefix = name.startsWith(PREFIX_EXPERIMENTAL_VERSION) ? PREFIX_EXPERIMENTAL_VERSION : "";
				String version = name.substring(prefix.length());
				int index = version.indexOf('.');
				index = index >= 0 ? version.indexOf('.', index + 1) : -1;
				return prefix + (index >= 0 ? version.substring(0, index) : version);
			}
		}

		public final List<Version> versions;
		public final List<String> texts;

		public Entry(List<Version> versions, List<String> texts) {
			this.versions = versions;
			this.texts = texts;
		}

		private String getSingleMajorMinorOrNull() {
			String majorMinor = null;
			for (Version version : versions) {
				String versionMajorMinor = version.getMajorMinor();
				if (majorMinor == null) {
					majorMinor = versionMajorMinor;
				} else if (!versionMajorMinor.equals(majorMinor)) {
					majorMinor = null;
					break;
				}
			}
			return majorMinor;
		}

		@Override
		public int describeContents() {
			return 0;
		}

		@Override
		public void writeToParcel(Parcel dest, int flags) {
			dest.writeInt(versions.size());
			for (Version version : versions) {
				dest.writeString(version.name);
				dest.writeString(version.date);
			}
			dest.writeInt(texts.size());
			for (String text : texts) {
				dest.writeString(text);
			}
		}

		public static final Creator<Entry> CREATOR = new Creator<Entry>() {
			@Override
			public Entry createFromParcel(Parcel source) {
				int versionsSize = source.readInt();
				ArrayList<Version> versions = new ArrayList<>(versionsSize);
				for (int i = 0; i < versionsSize; i++) {
					String name = source.readString();
					String date = source.readString();
					versions.add(new Version(name, date));
				}
				int textsSize = source.readInt();
				ArrayList<String> texts = new ArrayList<>(textsSize);
				for (int i = 0; i < textsSize; i++) {
					String text = source.readString();
					texts.add(text);
				}
				return new Entry(versions, texts);
			}

			@Override
			public Entry[] newArray(int size) {
				return new Entry[size];
			}
		};
	}

	private final Callback callback;
	private final List<Locale> locales;

	public ReadChangelogTask(Callback callback, List<Locale> locales) {
		this.callback = callback;
		this.locales = locales;
	}

	// Changelogs are packaged into APK from "metadata" directory at build time (see build.gradle),
	// so they are available without network. GitHub removed Subversion protocol used before in 2024.
	private static final String ASSETS_DIRECTORY = "changelog";

	private static String readAsset(AssetManager assets, String path) throws IOException {
		try (InputStream input = assets.open(path)) {
			ByteArrayOutputStream output = new ByteArrayOutputStream();
			byte[] buffer = new byte[4096];
			int count;
			while ((count = input.read(buffer)) >= 0) {
				output.write(buffer, 0, count);
			}
			return new String(output.toByteArray(), "UTF-8");
		} catch (FileNotFoundException e) {
			return null;
		}
	}

	@Override
	protected Pair<ErrorItem, List<Entry>> run() {
		AssetManager assets = MainApplication.getInstance().getAssets();
		try {
			HashSet<String> metadataDirs = new HashSet<>();
			String[] metadataFiles = assets.list(ASSETS_DIRECTORY);
			if (metadataFiles != null) {
				for (String name : metadataFiles) {
					// Directories of locales have no extension, unlike "versions.json"
					if (!name.contains(".")) {
						metadataDirs.add(name);
					}
				}
			}
			String versionsFile = readAsset(assets, ASSETS_DIRECTORY + "/versions.json");
			if (metadataDirs.isEmpty() || versionsFile == null) {
				return new Pair<>(new ErrorItem(ErrorItem.Type.UNKNOWN), null);
			}
			JSONArray versionsArray = new JSONObject(versionsFile).getJSONArray("versions");

			ArrayList<String> changelogLocales = new ArrayList<>();
			for (Locale locale : locales) {
				String language = locale.getLanguage();
				String country = locale.getCountry();
				if (!StringUtils.isEmpty(country) && metadataDirs.contains(language + "-" + country)) {
					changelogLocales.add(language + "-" + country);
				} else if (metadataDirs.contains(language)) {
					changelogLocales.add(language);
				} else {
					for (String metadataDir : metadataDirs) {
						if (metadataDir.startsWith(language + "-")) {
							changelogLocales.add(metadataDir);
						}
					}
				}
			}
			for (String fallbackLocaleDir : Arrays.asList("en-US", "en")) {
				if (metadataDirs.contains(fallbackLocaleDir)) {
					changelogLocales.add(fallbackLocaleDir);
				}
			}

			String changelogDirectory = null;
			HashSet<String> changelogFiles = new HashSet<>();
			for (String localeDir : changelogLocales) {
				String directory = ASSETS_DIRECTORY + "/" + localeDir + "/changelogs";
				String[] files = assets.list(directory);
				if (files != null && files.length > 0) {
					changelogDirectory = directory;
					changelogFiles.addAll(Arrays.asList(files));
					break;
				}
			}
			if (changelogDirectory == null) {
				return new Pair<>(new ErrorItem(ErrorItem.Type.UNKNOWN), null);
			}

			TreeMap<Long, Entry> entriesMap = new TreeMap<>();
			for (int i = 0; i < versionsArray.length(); i++) {
				JSONObject jsonObject = versionsArray.getJSONObject(i);
				long code = jsonObject.getLong("code");
				String name = jsonObject.getString("name");
				String date = jsonObject.getString("date");
				Entry entry = entriesMap.get(code);
				if ((entry == null || entry.texts.isEmpty()) && jsonObject.optBoolean("changelog")) {
					String file = code + ".txt";
					String changelog = changelogFiles.contains(file)
							? readAsset(assets, changelogDirectory + "/" + file) : null;
					if (changelog != null) {
						entry = new Entry(entry != null ? entry.versions : new ArrayList<>(),
								entry != null ? entry.texts : new ArrayList<>());
						entry.texts.add(changelog);
						entriesMap.put(code, entry);
					}
				}
				if (entry == null) {
					entry = new Entry(new ArrayList<>(), new ArrayList<>());
					entriesMap.put(code, entry);
				}
				entry.versions.add(new Entry.Version(name, date));
			}

			ArrayList<Entry> entries = new ArrayList<>(entriesMap.size());
			for (Entry entry : entriesMap.values()) {
				if (!entries.isEmpty()) {
					Entry lastEntry = entries.get(entries.size() - 1);
					if (entry.texts.isEmpty()) {
						lastEntry.versions.addAll(entry.versions);
					} else {
						String majorMinor = entry.getSingleMajorMinorOrNull();
						String lastMajorMinor = lastEntry.getSingleMajorMinorOrNull();
						if (majorMinor != null && majorMinor.equals(lastMajorMinor)) {
							lastEntry.versions.addAll(entry.versions);
							lastEntry.texts.addAll(entry.texts);
						} else {
							entries.add(entry);
						}
					}
				} else if (!entry.texts.isEmpty()) {
					entries.add(entry);
				}
			}
			Collections.reverse(entries);
			for (Entry entry : entries) {
				// The newest changes are displayed first, as well as the newest versions
				Collections.reverse(entry.texts);
			}
			return new Pair<>(null, entries);
		} catch (IOException e) {
			e.printStackTrace();
			return new Pair<>(new ErrorItem(ErrorItem.Type.UNKNOWN), null);
		} catch (JSONException e) {
			e.printStackTrace();
			return new Pair<>(new ErrorItem(ErrorItem.Type.INVALID_RESPONSE), null);
		}
	}

	@Override
	protected void onComplete(Pair<ErrorItem, List<Entry>> result) {
		callback.onReadChangelogComplete(result.second, result.first);
	}
}
