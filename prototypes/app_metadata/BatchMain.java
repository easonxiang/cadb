package com.cadb.probe;

import android.content.res.AssetManager;
import android.content.res.Configuration;
import android.content.res.Resources;
import android.content.res.XmlResourceParser;
import android.content.Context;
import android.content.ContextWrapper;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.drawable.Drawable;
import android.os.UserHandle;
import android.util.DisplayMetrics;
import java.io.ByteArrayOutputStream;
import java.io.DataOutputStream;
import java.lang.reflect.Constructor;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import android.os.IBinder;
import java.nio.charset.StandardCharsets;
import java.util.UUID;

public final class BatchMain {
    private static final String ANDROID = "http://schemas.android.com/apk/res/android";
    private static final String PATH_RE = "^/(data/app|system/(app|priv-app|product/(app|priv-app)|vendor/(app|priv-app)|system_ext/(app|priv-app))|system_ext/(app|priv-app)|product/(app|priv-app|overlay)|vendor/(app|priv-app)|odm/(app|priv-app)|oem/(app|priv-app)|apex/[A-Za-z0-9_.-]+/(app|priv-app)|mnt/expand/[A-Za-z0-9-]{1,64}/app)/[A-Za-z0-9_./=+~-]+\\.apk$";
    private static final int ICON_SIZE = 96;
    private static final int ICON_MAX_BYTES = 128 * 1024;
    private static final int LABEL_MAX_BYTES = 4096;
    private static final int VERSION_MAX_BYTES = 4096;
    private static final int QUERY_MAX_BYTES = 4 * 1024 * 1024;

    private static String deviceLocaleTags(Resources system) {
        try {
            Class<?> localeList = Class.forName("android.os.LocaleList");
            Object locales = localeList.getMethod("getDefault").invoke(null);
            return (String) localeList.getMethod("toLanguageTags").invoke(locales);
        } catch (Throwable ignored) {
            java.util.Locale locale = system.getConfiguration().locale;
            return locale == null ? "" : locale.toString().replace('_', '-');
        }
    }

    private static Drawable loadDrawable(Resources resources, int resourceId)
            throws Exception {
        try {
            Method method = Resources.class.getMethod("getDrawable", int.class,
                                                       android.content.res.Resources.Theme.class);
            return (Drawable) method.invoke(resources, resourceId,
                                             resources.newTheme());
        } catch (NoSuchMethodException ignored) {
            Method method = Resources.class.getMethod("getDrawable", int.class);
            return (Drawable) method.invoke(resources, resourceId);
        }
    }

    private static void writeBytes(DataOutputStream out, byte[] data) throws Exception {
        out.writeInt(data.length); out.write(data);
    }
    private static void writeString(DataOutputStream out, String value) throws Exception {
        writeBytes(out, value.getBytes(StandardCharsets.UTF_8));
    }

    private static final class Result {
        int status;
        String locale = "";
        String pkg = "";
        String label = "";
        String versionName = "";
        String storageUuid = "";
        boolean versionAvailable;
        boolean storageAvailable;
        boolean appBytesAvailable;
        boolean dataBytesAvailable;
        boolean cacheBytesAvailable;
        long appBytes;
        long dataBytes;
        long cacheBytes;
        String iconType = "";
        byte[] png = new byte[0];
    }

    /** app_process has no app Context; this supplies only the shell op package. */
    private static final class ShellContext extends ContextWrapper {
        ShellContext() { super(null); }
        @Override public String getOpPackageName() { return "com.android.shell"; }
    }

    private static Object service(String serviceName, String interfaceName)
            throws Exception {
        Class<?> serviceManager = Class.forName("android.os.ServiceManager");
        IBinder binder = (IBinder) serviceManager
                .getMethod("getService", String.class)
                .invoke(null, serviceName);
        if (binder == null) throw new IllegalStateException("missing " + serviceName);
        Class<?> stub = Class.forName(interfaceName + "$Stub");
        return stub.getMethod("asInterface", IBinder.class).invoke(null, binder);
    }

    private static Object packageInfo(String pkg) throws Exception {
        Object manager = service("package", "android.content.pm.IPackageManager");
        Class<?> iface = Class.forName("android.content.pm.IPackageManager");
        for (Method method : iface.getMethods()) {
            String name = method.getName();
            if (!"getPackageInfo".equals(name) &&
                    !"getPackageInfoAsUser".equals(name)) continue;
            Class<?>[] parameters = method.getParameterTypes();
            if (parameters.length != 3 || parameters[0] != String.class ||
                    parameters[2] != int.class ||
                    (parameters[1] != int.class && parameters[1] != long.class))
                continue;
            Object flags;
            if (parameters[1] == long.class) flags = Long.valueOf(0L);
            else flags = Integer.valueOf(0);
            try {
                return method.invoke(manager, pkg, flags, 0);
            } catch (InvocationTargetException error) {
                Throwable cause = error.getCause();
                if (cause != null) throw new Exception(cause);
                throw error;
            }
        }
        throw new NoSuchMethodException("PackageManager getPackageInfo");
    }

    private static Object queryStorageStats(String volumeUuid, String pkg)
            throws Exception {
        Class<?> iface = Class.forName("android.app.usage.IStorageStatsManager");
        Object binderService = service("storagestats",
                "android.app.usage.IStorageStatsManager");
        Class<?> managerClass = Class.forName("android.app.usage.StorageStatsManager");
        try {
            // The public wrapper correctly converts UUID_DEFAULT to the null
            // volume ID expected by StorageStatsService for internal storage.
            Object manager = managerClass
                    .getConstructor(Context.class, iface)
                    .newInstance(new ShellContext(), binderService);
            Method query = managerClass.getMethod("queryStatsForPackage",
                    UUID.class, String.class, UserHandle.class);
            return query.invoke(manager, UUID.fromString(volumeUuid), pkg,
                    UserHandle.getUserHandleForUid(0));
        } catch (InvocationTargetException error) {
            Throwable cause = error.getCause();
            if (cause != null) throw new Exception(cause);
            throw error;
        }
    }

    private static int itemError(Throwable error) {
        Throwable cause = error;
        while (cause instanceof Exception && cause.getCause() != null)
            cause = cause.getCause();
        if (cause instanceof SecurityException) return 2; // CADB_ERR_PERMISSION_DENIED
        if (cause instanceof java.io.IOException) return 3; // CADB_ERR_IO
        if (cause.getClass().getName().contains("NameNotFoundException"))
            return 4; // CADB_ERR_COMMAND_FAILED (package changed during query)
        if (cause instanceof ClassNotFoundException ||
                cause instanceof NoSuchMethodException ||
                cause instanceof NoSuchFieldException || cause instanceof LinkageError)
            return 6; // CADB_ERR_NOT_SUPPORTED
        return 5; // CADB_ERR_INTERNAL
    }

    private static Result readOne(String pkg, String[] paths, int first, int pathCount,
                                  Resources system, boolean includeExtended) {
        Result result = new Result();
        result.pkg = pkg;
        result.locale = deviceLocaleTags(system);
        if (includeExtended) {
            try {
                Object info = packageInfo(pkg);
                Class<?> infoClass = Class.forName("android.content.pm.PackageInfo");
                String version = (String) infoClass.getField("versionName").get(info);
                if (version != null &&
                        version.getBytes(StandardCharsets.UTF_8).length <= VERSION_MAX_BYTES) {
                    result.versionName = version;
                    result.versionAvailable = true;
                }
                Object application = infoClass.getField("applicationInfo").get(info);
                if (application == null) throw new IllegalStateException("missing application info");
                Object volume = application.getClass().getField("storageUuid").get(application);
                if (volume == null) throw new IllegalStateException("missing storage volume UUID");
                result.storageUuid = volume.toString();
                result.storageAvailable = true;
                Object stats = queryStorageStats(result.storageUuid, pkg);
                Class<?> statsClass = Class.forName("android.app.usage.StorageStats");
                result.appBytes = ((Long) statsClass.getMethod("getAppBytes").invoke(stats)).longValue();
                result.dataBytes = ((Long) statsClass.getMethod("getDataBytes").invoke(stats)).longValue();
                result.cacheBytes = ((Long) statsClass.getMethod("getCacheBytes").invoke(stats)).longValue();
                result.appBytesAvailable = result.appBytes >= 0L;
                result.dataBytesAvailable = result.dataBytes >= 0L;
                result.cacheBytesAvailable = result.cacheBytes >= 0L;
            } catch (Throwable error) {
                result.status = itemError(error);
            }
        }
        AssetManager assets = null;
        try {
            if (!pkg.matches("[A-Za-z_][A-Za-z0-9_]*(\\.[A-Za-z_][A-Za-z0-9_]*)*"))
                throw new IllegalArgumentException("invalid package name");
            Constructor<AssetManager> constructor = AssetManager.class.getDeclaredConstructor();
            constructor.setAccessible(true);
            assets = constructor.newInstance();
            Method addPath = AssetManager.class.getDeclaredMethod("addAssetPath", String.class);
            addPath.setAccessible(true);
            int baseCookie = 0;
            for (int i = 0; i < pathCount; i++) {
                String path = paths[first + i];
                if (!path.matches(PATH_RE) || path.contains("/../") || path.endsWith("/.."))
                    throw new IllegalArgumentException("invalid APK path");
                int cookie = (Integer) addPath.invoke(assets, path);
                if (cookie == 0) throw new IllegalArgumentException("bad APK resource path");
                if (i == 0) baseCookie = cookie;
            }
            Configuration config = new Configuration(system.getConfiguration());
            DisplayMetrics metrics = new DisplayMetrics();
            metrics.setTo(system.getDisplayMetrics());
            Resources resources = new Resources(assets, metrics, config);
            int labelId = 0, iconId = 0;
            String literalLabel = "";
            XmlResourceParser parser = assets.openXmlResourceParser(baseCookie, "AndroidManifest.xml");
            try {
                boolean manifestMatches = false;
                while (parser.next() != 1) {
                    if (parser.getEventType() == 2 && "manifest".equals(parser.getName())) {
                        manifestMatches = pkg.equals(parser.getAttributeValue(null, "package"));
                    }
                    if (parser.getEventType() == 2 && "application".equals(parser.getName())) {
                        if (!manifestMatches) throw new IllegalArgumentException("APK package mismatch");
                        labelId = parser.getAttributeResourceValue(ANDROID, "label", 0);
                        iconId = parser.getAttributeResourceValue(ANDROID, "icon", 0);
                        String literal = parser.getAttributeValue(ANDROID, "label");
                        // A literal is a usable label. Unresolved resource/theme
                        // references are not user-facing names and must be absent.
                        if (labelId == 0 && literal != null
                                && !literal.startsWith("@") && !literal.startsWith("?"))
                            literalLabel = literal;
                        break;
                    }
                }
            } finally { parser.close(); }
            result.label = literalLabel;
            if (labelId != 0) {
                try {
                    String text = resources.getText(labelId).toString();
                    if (text.getBytes(StandardCharsets.UTF_8).length <= LABEL_MAX_BYTES)
                        result.label = text;
                } catch (Throwable ignored) { result.label = ""; }
            }
            if (iconId != 0) {
                try {
                    Drawable drawable = loadDrawable(resources, iconId);
                    result.iconType = drawable.getClass().getName();
                    Bitmap bitmap = Bitmap.createBitmap(ICON_SIZE, ICON_SIZE, Bitmap.Config.ARGB_8888);
                    try {
                        Canvas canvas = new Canvas(bitmap);
                        drawable.setBounds(0, 0, ICON_SIZE, ICON_SIZE);
                        drawable.draw(canvas);
                        ByteArrayOutputStream encoded = new ByteArrayOutputStream();
                        if (bitmap.compress(Bitmap.CompressFormat.PNG, 100, encoded)) {
                            byte[] png = encoded.toByteArray();
                            if (png.length <= ICON_MAX_BYTES) result.png = png;
                        }
                    } finally { bitmap.recycle(); }
                } catch (Throwable ignored) { result.png = new byte[0]; }
            }
        } catch (Throwable t) {
            if (result.status == 0) result.status = 1; // CADB_ERR_PROTOCOL
            result.label = "";
            result.png = new byte[0];
        } finally {
            if (assets != null) try { assets.close(); } catch (Throwable ignored) { }
        }
        return result;
    }

    public static void main(String[] args) throws Exception {
        if (args.length < 2 || (!"0".equals(args[1]) && !"1".equals(args[1])))
            throw new IllegalArgumentException("invalid metadata mode");
        int count = Integer.parseInt(args[0]);
        boolean includeExtended = "1".equals(args[1]);
        if (count < 0 || count > 32) throw new IllegalArgumentException("invalid count");
        Result[] results = new Result[count];
        int arg = 2;
        Resources system = Resources.getSystem();
        for (int i = 0; i < count; i++) {
            String pkg = args[arg++];
            int npaths = Integer.parseInt(args[arg++]);
            if (npaths < 1 || npaths > 16 || arg + npaths > args.length)
                throw new IllegalArgumentException("invalid path count");
            results[i] = readOne(pkg, args, arg, npaths, system, includeExtended);
            arg += npaths;
        }
        if (arg != args.length) throw new IllegalArgumentException("extra arguments");
        DataOutputStream out = new DataOutputStream(System.out);
        out.writeInt(0x434d5034);
        out.writeInt(count);
        int total = 8;
        for (Result r : results) {
            byte[] locale = r.locale.getBytes(StandardCharsets.UTF_8);
            byte[] pkg = r.pkg.getBytes(StandardCharsets.UTF_8);
            byte[] label = r.label.getBytes(StandardCharsets.UTF_8);
            byte[] version = r.versionName.getBytes(StandardCharsets.UTF_8);
            byte[] volume = r.storageUuid.getBytes(StandardCharsets.UTF_8);
            byte[] png = r.png;
            if (total + label.length + version.length + volume.length + png.length > QUERY_MAX_BYTES) {
                png = new byte[0];
            }
            if (total + label.length + version.length + volume.length + png.length > QUERY_MAX_BYTES) {
                label = new byte[0];
            }
            out.writeInt(r.status);
            writeBytes(out, locale); writeBytes(out, pkg);
            out.writeBoolean(label.length > 0); writeBytes(out, label);
            out.writeBoolean(r.versionAvailable); writeBytes(out, version);
            out.writeBoolean(r.storageAvailable); writeBytes(out, volume);
            out.writeBoolean(r.appBytesAvailable); out.writeLong(r.appBytes);
            out.writeBoolean(r.dataBytesAvailable); out.writeLong(r.dataBytes);
            out.writeBoolean(r.cacheBytesAvailable); out.writeLong(r.cacheBytes);
            writeString(out, r.iconType);
            out.writeBoolean(png.length > 0); writeBytes(out, png);
            total += label.length + version.length + volume.length + png.length;
        }
        out.flush();
    }
}
