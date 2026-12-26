
# BrowserPS5: the microphone (ENABLE_MEDIA_STREAM). As on the GTK and WPE ports, the UIProcess asks the
# WebProcess for the devices: GStreamer runs there only.
if (ENABLE_MEDIA_STREAM)
    list(APPEND WebKit_SOURCES
        UIProcess/glib/UserMediaPermissionRequestManagerProxyGLib.cpp
        WebProcess/glib/UserMediaCaptureManager.cpp
    )
    list(APPEND WebKit_MESSAGES_IN_FILES WebProcess/glib/UserMediaCaptureManager)
    list(APPEND WebKit_PRIVATE_INCLUDE_DIRECTORIES "${WEBKIT_DIR}/WebProcess/glib")
endif ()
