// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.content.res.AssetFileDescriptor;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.graphics.Point;
import android.net.Uri;
import android.os.CancellationSignal;
import android.os.ParcelFileDescriptor;
import android.provider.DocumentsContract;
import android.provider.DocumentsContract.Document;
import android.provider.DocumentsContract.Root;
import android.provider.DocumentsProvider;
import android.util.Log;
import android.webkit.MimeTypeMap;

import java.io.File;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.util.Locale;

public final class IosFiles extends DocumentsProvider {
    private static final String TAG = "iDroid";
    static final String AUTHORITY = "dev.idroid.panel.files";

    private static final String LOCAL_STORAGE = "group.com.apple.FileProvider.LocalStorage";
    private static final String METADATA = ".com.apple.mobile_container_manager.metadata.plist";

    private static final String[] ROOT_COLUMNS = {
            Root.COLUMN_ROOT_ID, Root.COLUMN_FLAGS, Root.COLUMN_ICON, Root.COLUMN_TITLE,
            Root.COLUMN_SUMMARY, Root.COLUMN_DOCUMENT_ID, Root.COLUMN_AVAILABLE_BYTES, Root.COLUMN_MIME_TYPES,
    };
    private static final String[] DOCUMENT_COLUMNS = {
            Document.COLUMN_DOCUMENT_ID, Document.COLUMN_MIME_TYPE, Document.COLUMN_DISPLAY_NAME,
            Document.COLUMN_LAST_MODIFIED, Document.COLUMN_FLAGS, Document.COLUMN_SIZE,
    };

    private static volatile IosFiles provider;
    private int opened;

    @Override public boolean onCreate() {
        provider = this;
        return true;
    }

    static boolean inUse() {
        IosFiles current = provider;
        if (current == null) return false;
        synchronized (current) { return current.opened != 0; }
    }

    static String identifier(File dir) {
        File meta = new File(dir, METADATA);
        try {
            if (!dir.isDirectory() || !meta.isFile() || meta.length() > 1048576
                    || !meta.getCanonicalFile().equals(meta.getAbsoluteFile())) return null;
            java.util.Map<String, String> info = IpaPayload.read(java.nio.file.Files.readAllBytes(meta.toPath()));
            return info == null ? null : info.get("MCMMetadataIdentifier");
        } catch (IOException | RuntimeException e) { return null; }
    }

    private static String rootId(Context c, Device d) {
        File home = d.home(c);
        File var = new File(home, "root/private/var");
        try {
            if (BackupActivity.busy || DownloadService.running() || !d.installed(c)
                    || new File(Volumes.store(home), ".pending").exists()
                    || !var.getAbsoluteFile().equals(var.getCanonicalFile())) return null;
            return d.name().toLowerCase(Locale.ROOT) + "." + Volumes.active(home) + "."
                    + android.system.Os.stat(var.getPath()).st_ino;
        } catch (IOException | android.system.ErrnoException e) { return null; }
    }

    private static File localStorage(Context c, Device d) {
        File[] groups = new File(d.home(c), "root/private/var/mobile/Containers/Shared/AppGroup").listFiles();
        if (groups == null) return null;
        for (File group : groups) {
            if (!LOCAL_STORAGE.equals(identifier(group))) continue;
            File storage = new File(group, "File Provider Storage");
            File folder = new File(storage, "iDroid Shared");
            try {
                if (!storage.isDirectory() || !folder.getCanonicalFile().equals(folder.getAbsoluteFile())
                        || java.nio.file.Files.isSymbolicLink(folder.toPath())) continue;
                if (folder.mkdir()) shared(folder);
                if (folder.isDirectory()) return folder;
            } catch (IOException ignored) { }
        }
        return null;
    }

    static void showFolder(android.app.Activity host) {
        Device d = Device.current(host);
        String root = rootId(host, d);
        if (root != null && d.ios()) {
            rootsChanged(host);
            android.content.Intent intent = new android.content.Intent(android.content.Intent.ACTION_OPEN_DOCUMENT_TREE)
                    .putExtra(DocumentsContract.EXTRA_INITIAL_URI, DocumentsContract.buildDocumentUri(AUTHORITY, root + ":"));
            try { host.startActivity(intent); return; }
            catch (android.content.ActivityNotFoundException ignored) { }
        }
        android.widget.Toast.makeText(host, R.string.shared_detail, android.widget.Toast.LENGTH_LONG).show();
    }

    private Device device(String root) {
        int dot = root.indexOf('.');
        if (dot < 0) return null;
        for (Device d : Device.values())
            if (d.ios() && d.name().toLowerCase(Locale.ROOT).equals(root.substring(0, dot)))
                return d.installed(getContext()) ? d : null;
        return null;
    }

    private File base(String root) {
        Device d = device(root);
        if (d == null) return null;
        return root.equals(rootId(getContext(), d)) ? localStorage(getContext(), d) : null;
    }

    private File file(String id) throws FileNotFoundException {
        int colon = id.indexOf(':');
        File base = colon < 0 ? null : base(id.substring(0, colon));
        if (base == null) throw new FileNotFoundException("no root for " + id);
        return inside(base, id.substring(colon + 1), id);
    }

    private static File inside(File base, String rel, String id) throws FileNotFoundException {
        File f = base;
        if (rel.isEmpty()) return base;
        for (String part : rel.split("/", -1)) {
            if (part.isEmpty() || part.startsWith(".") || part.indexOf(':') >= 0 || part.indexOf(0) >= 0)
                throw new FileNotFoundException(id);
            f = new File(f, part);
            if (java.nio.file.Files.isSymbolicLink(f.toPath())) throw new FileNotFoundException(id);
        }
        try {
            if (!f.getAbsoluteFile().equals(f.getCanonicalFile())) throw new FileNotFoundException(id);
            if (f.exists() && !f.isDirectory() && (!f.isFile() || android.system.Os.lstat(f.getPath()).st_nlink != 1))
                throw new FileNotFoundException(id);
        } catch (IOException | android.system.ErrnoException e) { throw new FileNotFoundException(id); }
        return f;
    }

    static void rootsChanged(Context c) {
        c.getContentResolver().notifyChange(DocumentsContract.buildRootsUri(AUTHORITY), null, false);
    }

    private String id(String parentId, String name) {
        int colon = parentId.indexOf(':');
        String rel = parentId.substring(colon + 1);
        return parentId.substring(0, colon + 1) + (rel.isEmpty() ? name : rel + "/" + name);
    }

    private static String root(String id) {
        return id.substring(0, Math.max(0, id.indexOf(':')));
    }

    private static String parent(String id) {
        int colon = id.indexOf(':'), slash = id.lastIndexOf('/');
        return slash > colon ? id.substring(0, slash) : id.substring(0, colon + 1);
    }

    @Override
    public synchronized Cursor queryRoots(String[] projection) {
        MatrixCursor c = new MatrixCursor(projection != null ? projection : ROOT_COLUMNS);
        Context ctx = getContext();
        for (Device d : Device.listed()) {
            if (!d.ios() || !d.installed(ctx)) continue;
            String root = rootId(ctx, d);
            if (root == null) continue;
            File files = localStorage(ctx, d);
            if (files != null) addRoot(c, d, root, files);
        }
        c.setNotificationUri(ctx.getContentResolver(), DocumentsContract.buildRootsUri(AUTHORITY));
        return c;
    }

    private void addRoot(MatrixCursor c, Device d, String id, File dir) {
        MatrixCursor.RowBuilder row = c.newRow();
        row.add(Root.COLUMN_ROOT_ID, id);
        row.add(Root.COLUMN_DOCUMENT_ID, id + ":");
        row.add(Root.COLUMN_TITLE, getContext().getString(R.string.shared_folder) + " · " + d.name);
        row.add(Root.COLUMN_SUMMARY, getContext().getString(R.string.shared_detail));
        row.add(Root.COLUMN_FLAGS, Root.FLAG_SUPPORTS_CREATE | Root.FLAG_LOCAL_ONLY | Root.FLAG_SUPPORTS_IS_CHILD);
        row.add(Root.COLUMN_ICON, R.mipmap.ic_launcher);
        row.add(Root.COLUMN_AVAILABLE_BYTES, dir.getUsableSpace());
        row.add(Root.COLUMN_MIME_TYPES, "*/*");
    }

    @Override
    public synchronized Cursor queryDocument(String id, String[] projection) throws FileNotFoundException {
        MatrixCursor c = new MatrixCursor(projection != null ? projection : DOCUMENT_COLUMNS);
        File f = file(id);
        if (!f.exists()) throw new FileNotFoundException(id);
        addDocument(c, id, f);
        return c;
    }

    @Override
    public synchronized Cursor queryChildDocuments(String parentId, String[] projection, String sortOrder)
            throws FileNotFoundException {
        MatrixCursor c = new MatrixCursor(projection != null ? projection : DOCUMENT_COLUMNS);
        int colon = parentId.indexOf(':');
        File base = colon < 0 ? null : base(parentId.substring(0, colon));
        if (base == null) throw new FileNotFoundException("no root for " + parentId);
        File[] children = inside(base, parentId.substring(colon + 1), parentId).listFiles();
        if (children != null) {
            for (File f : children) {
                if (f.getName().startsWith(".")) continue;
                String childId = id(parentId, f.getName());
                try {
                    inside(base, childId.substring(colon + 1), childId);
                } catch (FileNotFoundException e) {
                    continue;
                }
                addDocument(c, childId, f);
            }
        }
        c.setNotificationUri(getContext().getContentResolver(),
                DocumentsContract.buildChildDocumentsUri(AUTHORITY, parentId));
        return c;
    }

    private void addDocument(MatrixCursor c, String id, File f) {
        int flags = 0;
        boolean top = id.endsWith(":");
        if (f.isDirectory()) {
            if (f.canWrite()) flags |= Document.FLAG_DIR_SUPPORTS_CREATE;
        } else if (f.canWrite()) {
            flags |= Document.FLAG_SUPPORTS_WRITE;
        }
        if (mime(f).startsWith("image/")) flags |= Document.FLAG_SUPPORTS_THUMBNAIL;
        if (!top && f.getParentFile() != null && f.getParentFile().canWrite())
            flags |= Document.FLAG_SUPPORTS_DELETE | Document.FLAG_SUPPORTS_RENAME;
        MatrixCursor.RowBuilder row = c.newRow();
        row.add(Document.COLUMN_DOCUMENT_ID, id);
        row.add(Document.COLUMN_DISPLAY_NAME, top ? getContext().getString(R.string.shared_folder) : f.getName());
        row.add(Document.COLUMN_MIME_TYPE, mime(f));
        row.add(Document.COLUMN_SIZE, f.isDirectory() ? null : f.length());
        row.add(Document.COLUMN_LAST_MODIFIED, f.lastModified());
        row.add(Document.COLUMN_FLAGS, flags);
    }

    private static String mime(File f) {
        if (f.isDirectory()) return Document.MIME_TYPE_DIR;
        String name = f.getName();
        int dot = name.lastIndexOf('.');
        if (dot >= 0) {
            String m = MimeTypeMap.getSingleton().getMimeTypeFromExtension(name.substring(dot + 1).toLowerCase(Locale.ROOT));
            if (m != null) return m;
        }
        return "application/octet-stream";
    }

    @Override
    public synchronized String getDocumentType(String id) throws FileNotFoundException {
        return mime(file(id));
    }

    @Override
    public synchronized boolean isChildDocument(String parentId, String id) {
        if (!root(parentId).equals(root(id))) return false;
        try {
            String p = file(parentId).getCanonicalPath(), c = file(id).getCanonicalPath();
            return c.startsWith(p + File.separator);
        } catch (IOException e) {
            return false;
        }
    }

    @Override
    public synchronized ParcelFileDescriptor openDocument(String id, String mode, CancellationSignal signal)
            throws FileNotFoundException {
        File f = file(id);
        if (!f.isFile()) throw new FileNotFoundException(id);
        int access = ParcelFileDescriptor.parseMode(mode) & ~ParcelFileDescriptor.MODE_CREATE;
        opened++;
        try {
            return ParcelFileDescriptor.open(f, access, new android.os.Handler(android.os.Looper.getMainLooper()),
                    error -> {
                        synchronized (IosFiles.this) { opened--; }
                        if ((access & ParcelFileDescriptor.MODE_WRITE_ONLY) != 0) changed(parent(id));
                    });
        } catch (IOException | RuntimeException e) {
            opened--;
            throw new FileNotFoundException(id);
        }
    }

    @Override
    public synchronized AssetFileDescriptor openDocumentThumbnail(String id, Point size, CancellationSignal signal)
            throws FileNotFoundException {
        ParcelFileDescriptor pfd = openDocument(id, "r", signal);
        return new AssetFileDescriptor(pfd, 0, AssetFileDescriptor.UNKNOWN_LENGTH);
    }

    @Override
    public synchronized String createDocument(String parentId, String mimeType, String displayName) throws FileNotFoundException {
        File dir = file(parentId);
        String name = displayName.replace('/', '_');
        if (name.isEmpty() || name.equals(".") || name.equals("..")) name = "_";
        File f = new File(dir, name);
        for (int n = 2; f.exists(); n++) {
            int dot = name.lastIndexOf('.');
            String stem = dot > 0 ? name.substring(0, dot) : name, ext = dot > 0 ? name.substring(dot) : "";
            f = new File(dir, stem + " (" + n + ")" + ext);
        }
        String id = id(parentId, f.getName());
        file(id);
        try {
            boolean made = Document.MIME_TYPE_DIR.equals(mimeType) ? f.mkdir() : f.createNewFile();
            if (!made) throw new IOException("not made");
        } catch (IOException e) {
            throw new FileNotFoundException("cannot make " + id + ": " + e.getMessage());
        }
        shared(f);
        changed(parentId);
        return id;
    }

    @Override
    public synchronized String renameDocument(String id, String displayName) throws FileNotFoundException {
        if (id.endsWith(":")) throw new FileNotFoundException(id);
        File f = file(id);
        String name = displayName.replace('/', '_');
        String parentId = parent(id), to = id(parentId, name);
        File t = file(to);
        if (t.exists() || !f.renameTo(t)) throw new FileNotFoundException("cannot rename " + id + " to " + name);
        changed(parentId);
        return to;
    }

    @Override
    public synchronized void deleteDocument(String id) throws FileNotFoundException {
        File f = file(id);
        if (id.endsWith(":")) throw new FileNotFoundException("a root is not deleted");
        if (!delete(f)) throw new FileNotFoundException("cannot delete " + id);
        changed(parent(id));
    }

    private static boolean delete(File f) {
        if (f.isDirectory() && !isLink(f)) {
            File[] all = f.listFiles();
            if (all != null) for (File c : all) delete(c);
        }
        return f.delete();
    }

    private static boolean isLink(File f) {
        try {
            File p = f.getParentFile();
            File here = p == null ? f : new File(p.getCanonicalFile(), f.getName());
            return !here.getCanonicalPath().equals(here.getAbsolutePath());
        } catch (IOException e) {
            return true;
        }
    }

    static void shared(File f) {
        if (!f.setReadable(true, false) || !f.setWritable(true, false))
            Log.w(TAG, "cannot share " + f);
        if (f.isDirectory()) f.setExecutable(true, false);
    }

    private void changed(String parentId) {
        Context c = getContext();
        Uri uri = DocumentsContract.buildChildDocumentsUri(AUTHORITY, parentId);
        c.getContentResolver().notifyChange(uri, null, false);
    }
}
