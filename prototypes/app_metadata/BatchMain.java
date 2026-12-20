package com.cadb.probe;

import android.content.res.AssetManager;
import android.content.res.Configuration;
import android.content.res.Resources;
import android.content.res.XmlResourceParser;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.drawable.Drawable;
import android.util.DisplayMetrics;
import java.io.ByteArrayOutputStream;
import java.io.DataOutputStream;
import java.lang.reflect.Constructor;
import java.lang.reflect.Method;
import java.nio.charset.StandardCharsets;

public final class BatchMain {
    private static final String ANDROID = "http://schemas.android.com/apk/res/android";
    private static final String PATH_RE = "^/(data/app|system/(app|priv-app|product/(app|priv-app)|vendor/(app|priv-app)|system_ext/(app|priv-app))|system_ext/(app|priv-app)|product/(app|priv-app|overlay)|vendor/(app|priv-app)|odm/(app|priv-app)|oem/(app|priv-app)|apex/[A-Za-z0-9_.-]+/(app|priv-app))/[A-Za-z0-9_./=+~-]+\\.apk$";
    private static final int ICON_SIZE = 96;
    private static final int ICON_MAX_BYTES = 128 * 1024;
    private static final int LABEL_MAX_BYTES = 4096;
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
        String iconType = "";
        byte[] png = new byte[0];
    }

    private static Result readOne(String pkg, String[] paths, int first, int pathCount,
                                  Resources system) {
        Result result = new Result();
        result.pkg = pkg;
        result.locale = deviceLocaleTags(system);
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
            result.status = 1;
            result.label = "";
            result.png = new byte[0];
        } finally {
            if (assets != null) try { assets.close(); } catch (Throwable ignored) { }
        }
        return result;
    }

    public static void main(String[] args) throws Exception {
        int count = Integer.parseInt(args[0]);
        if (count < 0 || count > 32) throw new IllegalArgumentException("invalid count");
        Result[] results = new Result[count];
        int arg = 1;
        Resources system = Resources.getSystem();
        for (int i = 0; i < count; i++) {
            String pkg = args[arg++];
            int npaths = Integer.parseInt(args[arg++]);
            if (npaths < 1 || npaths > 16 || arg + npaths > args.length)
                throw new IllegalArgumentException("invalid path count");
            results[i] = readOne(pkg, args, arg, npaths, system);
            arg += npaths;
        }
        if (arg != args.length) throw new IllegalArgumentException("extra arguments");
        DataOutputStream out = new DataOutputStream(System.out);
        out.writeInt(0x434d5033);
        out.writeInt(count);
        int total = 8;
        for (Result r : results) {
            byte[] locale = r.locale.getBytes(StandardCharsets.UTF_8);
            byte[] pkg = r.pkg.getBytes(StandardCharsets.UTF_8);
            byte[] label = r.label.getBytes(StandardCharsets.UTF_8);
            byte[] png = r.png;
            if (total + label.length + png.length > QUERY_MAX_BYTES) {
                label = new byte[0]; png = new byte[0];
            }
            out.writeInt(r.status);
            writeBytes(out, locale); writeBytes(out, pkg);
            out.writeBoolean(label.length > 0); writeBytes(out, label);
            writeString(out, r.iconType);
            out.writeBoolean(png.length > 0); writeBytes(out, png);
            total += label.length + png.length;
        }
        out.flush();
    }
}
