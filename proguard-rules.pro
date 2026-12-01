-dontobfuscate
-keep class com.mishiranu.dashchan.** { *; }
-keep class chan.** { *; }

# jsoup (built-in dvach forum) refers to annotations which are not packaged
-dontwarn javax.annotation.**
-dontwarn org.jsoup.**
