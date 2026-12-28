# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify AndroidFolder closes its server socket, checks peer UID, and reports missing children."""

from pathlib import Path
import subprocess
import tempfile
import unittest


PANEL = Path(__file__).resolve().parents[2] / "app/src/dev/idroid/panel"

STUBS = {
    "android.app.Activity": """
        extends android.content.Context
        public static final int RESULT_OK = -1;
        public void startActivityForResult(android.content.Intent i, int code) {}
        public void runOnUiThread(Runnable r) { r.run(); }
        public String getString(int id, Object... args) { return ""; }
    """,
    "android.R": """
        public static class string { public static final int cancel = 1; }
    """,
    "android.content.Intent": """
        public static final int FLAG_GRANT_READ_URI_PERMISSION = 1;
        public static final int FLAG_GRANT_PERSISTABLE_URI_PERMISSION = 64;
        public static final String ACTION_OPEN_DOCUMENT_TREE = "tree";
        public Intent(String action) {}
        public Intent addFlags(int flags) { return this; }
        public android.net.Uri getData() { return null; }
    """,
    "android.content.SharedPreferences": """
        public static final java.util.Map<String, String> values =
                new java.util.concurrent.ConcurrentHashMap<>();
        public String getString(String k, String d) {
            String v = values.get(k);
            return v != null ? v : d;
        }
        public java.util.Map<String, ?> getAll() { return values; }
        public Editor edit() { return new Editor(); }
        public static class Editor {
            public Editor putString(String k, String v) {
                if (v == null) values.remove(k);
                else values.put(k, v);
                return this;
            }
            public void apply() {}
        }
    """,
    "android.content.UriPermission": """
        private final android.net.Uri uri;
        public UriPermission(android.net.Uri uri) { this.uri = uri; }
        public boolean isReadPermission() { return true; }
        public android.net.Uri getUri() { return uri; }
    """,
    "android.database.Cursor": """
        implements java.io.Closeable
        public boolean moveToFirst() { return false; }
        public boolean moveToNext() { return false; }
        public String getString(int i) { return ""; }
        public long getLong(int i) { return 0L; }
        public boolean isNull(int i) { return true; }
        public void close() {}
    """,
    "android.content.ContentResolver": """
        public static volatile java.util.List<android.content.UriPermission> grants =
                new java.util.ArrayList<>();
        public static volatile boolean openInputStreamCalled;
        public static volatile boolean queryCalled;
        public java.util.List<android.content.UriPermission> getPersistedUriPermissions() {
            return grants;
        }
        public void takePersistableUriPermission(android.net.Uri u, int f) {}
        public void releasePersistableUriPermission(android.net.Uri u, int f) {}
        public android.database.Cursor query(android.net.Uri u, String[] proj, String s, String[] a, String o) {
            queryCalled = true;
            return new android.database.Cursor();
        }
        public java.io.InputStream openInputStream(android.net.Uri u) throws java.io.FileNotFoundException {
            openInputStreamCalled = true;
            throw new java.io.FileNotFoundException();
        }
    """,
    "android.content.Context": """
        public static final int MODE_PRIVATE = 0;
        public final ContentResolver resolver = new ContentResolver();
        public final SharedPreferences prefs = new SharedPreferences();
        public Context getApplicationContext() { return this; }
        public ContentResolver getContentResolver() { return resolver; }
        public SharedPreferences getSharedPreferences(String n, int m) { return prefs; }
    """,
    "android.content.ActivityNotFoundException": "extends RuntimeException",
    "android.net.Credentials": """
        private final int uid;
        public Credentials(int uid) { this.uid = uid; }
        public int getUid() { return uid; }
    """,
    "android.net.Uri": """
        private final String raw;
        private Uri(String raw) { this.raw = raw; }
        public static Uri parse(String s) { return new Uri(s); }
        @Override public String toString() { return raw; }
    """,
    "android.provider.DocumentsContract": """
        public static class Document {
            public static final String COLUMN_DOCUMENT_ID = "id";
            public static final String COLUMN_DISPLAY_NAME = "name";
            public static final String COLUMN_MIME_TYPE = "mime";
            public static final String COLUMN_SIZE = "size";
            public static final String COLUMN_LAST_MODIFIED = "modified";
            public static final String MIME_TYPE_DIR = "vnd.android.document/directory";
        }
        public static boolean isTreeUri(android.net.Uri u) { return true; }
        public static String getTreeDocumentId(android.net.Uri u) { return "root"; }
        public static android.net.Uri buildDocumentUriUsingTree(android.net.Uri t, String id) { return t; }
        public static android.net.Uri buildChildDocumentsUriUsingTree(android.net.Uri t, String id) { return t; }
    """,
    "android.net.LocalSocketAddress": """
        public enum Namespace { FILESYSTEM }
        public final String name;
        public LocalSocketAddress(String name, Namespace ns) { this.name = name; }
    """,
    "android.net.LocalSocket": """
        implements java.io.Closeable
        public static final int SOCKET_STREAM = 2;
        public static volatile LocalSocket lastBound;
        public final java.io.FileDescriptor fd = new java.io.FileDescriptor();
        public final java.util.concurrent.CountDownLatch closedLatch =
                new java.util.concurrent.CountDownLatch(1);
        public volatile int closeCount;
        public volatile int peerUid = 1000;
        public volatile byte[] inputBytes = new byte[0];
        public final java.io.ByteArrayOutputStream output = new java.io.ByteArrayOutputStream();
        public LocalSocket() {}
        public LocalSocket(int type) { lastBound = this; }
        public void bind(LocalSocketAddress addr) throws java.io.IOException {
            java.io.File f = new java.io.File(addr.name);
            try (java.io.FileOutputStream fos = new java.io.FileOutputStream(f)) {
                fos.write(1);
            }
        }
        public java.io.FileDescriptor getFileDescriptor() { return fd; }
        public Credentials getPeerCredentials() throws java.io.IOException { return new Credentials(peerUid); }
        public void setSoTimeout(int ms) throws java.io.IOException {}
        public volatile boolean inputStreamCalled;
        public java.io.InputStream getInputStream() throws java.io.IOException {
            inputStreamCalled = true;
            return new java.io.ByteArrayInputStream(inputBytes);
        }
        public java.io.OutputStream getOutputStream() throws java.io.IOException {
            return output;
        }
        public void close() throws java.io.IOException {
            ++closeCount;
            closedLatch.countDown();
        }
    """,
    "android.net.LocalServerSocket": """
        public static volatile LocalServerSocket lastCreated;
        public static final java.util.Map<java.io.FileDescriptor, LocalServerSocket> byFd =
                new java.util.concurrent.ConcurrentHashMap<>();
        public static final java.util.concurrent.BlockingQueue<LocalSocket> peers =
                new java.util.concurrent.LinkedBlockingQueue<>();
        public final java.io.FileDescriptor fd;
        public final java.util.concurrent.CountDownLatch inAccept =
                new java.util.concurrent.CountDownLatch(1);
        public final java.util.concurrent.CountDownLatch closedLatch =
                new java.util.concurrent.CountDownLatch(1);
        public volatile int closeCount;
        public volatile boolean stopped;
        public LocalServerSocket(java.io.FileDescriptor fd) throws java.io.IOException {
            this.fd = fd;
            byFd.put(fd, this);
            lastCreated = this;
        }
        public void wake() {
            stopped = true;
            byFd.remove(fd, this);
            peers.offer(new LocalSocket());
        }
        public LocalSocket accept() throws java.io.IOException {
            inAccept.countDown();
            if (stopped) throw new java.io.IOException("stopped");
            try {
                LocalSocket next = peers.take();
                if (stopped) throw new java.io.IOException("stopped");
                return next;
            } catch (InterruptedException e) {
                throw new java.io.IOException("interrupted", e);
            }
        }
        public void close() throws java.io.IOException {
            ++closeCount;
            byFd.remove(fd, this);
            closedLatch.countDown();
        }
    """,
    "android.system.OsConstants": "public static final int SHUT_RDWR = 2;",
    "android.system.ErrnoException": "extends Exception",
    "android.system.Os": """
        public static void shutdown(java.io.FileDescriptor fd, int how) throws ErrnoException {
            android.net.LocalServerSocket srv = android.net.LocalServerSocket.byFd.get(fd);
            if (srv != null) srv.wake();
        }
    """,
    "android.os.Process": "public static int myUid() { return 1000; }",
    "android.util.Log": """
        public static int i(String t, String s) { return 0; }
        public static int w(String t, String s) { return 0; }
        public static int w(String t, String s, Throwable e) { return 0; }
        public static int e(String t, String s, Throwable e) { return 0; }
        public static int e(String t, String s) { return 0; }
    """,
    "android.widget.Toast": """
        public static final int LENGTH_LONG = 1;
        public static Toast makeText(android.content.Context c, int id, int d) { return new Toast(); }
        public void show() {}
    """,
    "org.json.JSONException": "extends Exception",
    "org.json.JSONArray": """
        private final java.util.List<Object> items = new java.util.ArrayList<>();
        public JSONArray() {}
        public JSONArray(Object... vals) { java.util.Collections.addAll(items, vals); }
        public int length() { return items.size(); }
        public String getString(int i) throws JSONException {
            if (i < 0 || i >= items.size()) throw new JSONException();
            return (String) items.get(i);
        }
        public JSONObject getJSONObject(int i) throws JSONException {
            if (i < 0 || i >= items.size()) throw new JSONException();
            return (JSONObject) items.get(i);
        }
        public JSONArray put(Object o) { items.add(o); return this; }
    """,
    "org.json.JSONObject": """
        private final java.util.Map<String, Object> map = new java.util.HashMap<>();
        public JSONObject() {}
        public JSONObject(String raw) throws JSONException {
            if (raw.contains("\\"op\\":\\"item\\"")) map.put("op", "item");
            if (raw.contains("\\"op\\":\\"get\\"")) map.put("op", "get");
            if (raw.contains("\\"missing-doc\\"")) map.put("path", new JSONArray("missing-doc"));
            else map.put("path", new JSONArray());
        }
        public String getString(String k) throws JSONException {
            if (!map.containsKey(k)) throw new JSONException();
            return (String) map.get(k);
        }
        public JSONArray getJSONArray(String k) throws JSONException {
            if (!map.containsKey(k)) throw new JSONException();
            return (JSONArray) map.get(k);
        }
        public boolean getBoolean(String k) throws JSONException { return Boolean.TRUE.equals(map.get(k)); }
        public JSONObject put(String k, Object v) throws JSONException { map.put(k, v); return this; }
        public JSONObject put(String k, boolean v) throws JSONException { map.put(k, v); return this; }
        public JSONObject put(String k, long v) throws JSONException { map.put(k, v); return this; }
        @Override public String toString() { return "{}"; }
    """,
    "dev.idroid.panel.R": """
        public static class string {
            public static final int folder_title = 1, folder_detail = 2, folder_choose = 3,
                    ipa_no_picker = 4, folder_stop = 5, folder_selected = 6,
                    folder_failed = 7, folder_ready = 8;
        }
    """,
    "dev.idroid.panel.Dialogs": """
        public interface OnClickListener { void onClick(Object d, int which); }
        public static class Modal { public void setMessage(String s) {} }
        public static class Builder {
            public Builder setTitle(int id) { return this; }
            public Builder setMessage(int id) { return this; }
            public Builder setPositiveButton(int id, OnClickListener l) { return this; }
            public Builder setNegativeButton(int id, OnClickListener l) { return this; }
            public Builder setNeutralButton(int id, OnClickListener l) { return this; }
            public Modal show() { return new Modal(); }
        }
        public static Builder builder(android.app.Activity a) { return new Builder(); }
    """,
    "dev.idroid.panel.InstallJobs": 'static final String HELPER = "helper/";',
    "dev.idroid.panel.GuestFiles": """
        static int copy(android.content.Context c, String src, java.io.File dst) { return 1; }
    """,
    "dev.idroid.panel.Device": """
        public enum Device {
            PHONE;
            static java.io.File homeDir;
            boolean ios() { return true; }
            java.io.File home(android.content.Context c) { return homeDir; }
            static Device current(android.content.Context c) { return PHONE; }
        }
    """,
}

DRIVER = """package dev.idroid.panel;

import android.content.ContentResolver;
import android.content.Context;
import android.content.SharedPreferences;
import android.content.UriPermission;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.Uri;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.TimeUnit;

public class AndroidFolderLifecycleTest {
    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError("FAIL: " + msg);
    }

    private static byte[] frameRequest(String json) throws Exception {
        byte[] payload = json.getBytes(StandardCharsets.UTF_8);
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        DataOutputStream dos = new DataOutputStream(out);
        dos.writeInt(payload.length);
        dos.write(payload);
        dos.flush();
        return out.toByteArray();
    }

    public static void main(String[] args) throws Exception {
        Device.homeDir = new File(args[0]);
        Context ctx = new Context();
        String tree = "content://example/tree/root";
        SharedPreferences.values.put(Device.PHONE.name(), tree);
        ContentResolver.grants.add(new UriPermission(Uri.parse(tree)));

        AndroidFolder.start(ctx, Device.PHONE);
        LocalServerSocket srv = LocalServerSocket.lastCreated;
        LocalSocket bound = LocalSocket.lastBound;
        check(srv != null && bound != null, "listener started");
        check(srv.inAccept.await(2, TimeUnit.SECONDS), "listener entered accept()");

        // 1. Foreign UID peer is rejected before reading the request or querying the provider.
        LocalSocket foreign = new LocalSocket();
        foreign.peerUid = 2000;
        foreign.inputBytes = frameRequest("{\\"op\\":\\"get\\",\\"path\\":[\\"missing-doc\\"]}");
        LocalServerSocket.peers.offer(foreign);
        check(foreign.closedLatch.await(2, TimeUnit.SECONDS), "foreign peer closed");
        check(!foreign.inputStreamCalled, "foreign peer input stream was not read");
        check(!ContentResolver.queryCalled, "foreign peer did not query ContentResolver");
        check(foreign.output.size() == 0, "foreign peer received no response");
        check(!ContentResolver.openInputStreamCalled, "foreign peer did not open stream");

        // 2. Missing child returns framed {"error":"missing"} instead of dropping silently.
        LocalSocket missing = new LocalSocket();
        missing.peerUid = 1000;
        missing.inputBytes = frameRequest("{\\"op\\":\\"item\\",\\"path\\":[\\"missing-doc\\"]}");
        LocalServerSocket.peers.offer(missing);
        check(missing.closedLatch.await(2, TimeUnit.SECONDS), "missing peer closed");
        DataInputStream dis = new DataInputStream(new ByteArrayInputStream(missing.output.toByteArray()));
        int len = dis.readInt();
        byte[] body = new byte[len];
        dis.readFully(body);
        String reply = new String(body, StandardCharsets.UTF_8);
        check("{\\"error\\":\\"missing\\"}".equals(reply), "expected missing error, got: " + reply);

        // 3. stop() shuts down listener and closes BOTH LocalServerSocket and LocalSocket.
        AndroidFolder.stop(Device.PHONE);
        check(srv.closedLatch.await(2, TimeUnit.SECONDS), "LocalServerSocket closed on stop()");
        check(bound.closedLatch.await(2, TimeUnit.SECONDS), "LocalSocket closed on stop()");
        check(srv.closeCount == 1 && bound.closeCount == 1,
                "both server and socket closed once: srv=" + srv.closeCount + " sock=" + bound.closeCount);
        System.exit(0);
    }
}
"""


def write_stub(root: Path, fqcn: str, body: str) -> None:
    parts = fqcn.split(".")
    pkg = ".".join(parts[:-1])
    cls = parts[-1]
    stripped = body.strip()
    if stripped.startswith(f"public enum {cls}"):
        out = root / Path(*parts[:-1]) / f"{cls}.java"
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text(f"package {pkg};\n{stripped}\n", encoding="utf-8")
        return
    header = f"public class {cls}"
    if stripped.startswith("extends ") or stripped.startswith("implements "):
        first, *rest = stripped.split("\n", 1)
        header = f"{header} {first.strip()}"
        stripped = rest[0].strip() if rest else ""
    out = root / Path(*parts[:-1]) / f"{cls}.java"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(f"package {pkg};\n{header} {{\n{stripped}\n}}\n", encoding="utf-8")


class AndroidFolderLifecycleTest(unittest.TestCase):
    def test_folder_lifecycle(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src = root / "src"
            out = root / "out"
            home = root / "home"
            out.mkdir()
            home.mkdir()
            for fqcn, body in STUBS.items():
                write_stub(src, fqcn, body)
            driver = src / "dev/idroid/panel/AndroidFolderLifecycleTest.java"
            driver.parent.mkdir(parents=True, exist_ok=True)
            driver.write_text(DRIVER, encoding="utf-8")
            java_files = [str(p) for p in src.rglob("*.java")]
            java_files.append(str(PANEL / "AndroidFolder.java"))
            java_files.append(str(PANEL / "FolderStream.java"))
            comp = subprocess.run(
                ["javac", "--release", "8", "-encoding", "UTF-8", "-d", str(out), *java_files],
                capture_output=True,
                text=True,
            )
            self.assertEqual(comp.returncode, 0, comp.stdout + comp.stderr)
            run = subprocess.run(
                ["java", "-cp", str(out), "dev.idroid.panel.AndroidFolderLifecycleTest", str(home)],
                capture_output=True,
                text=True,
                timeout=15,
            )
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
