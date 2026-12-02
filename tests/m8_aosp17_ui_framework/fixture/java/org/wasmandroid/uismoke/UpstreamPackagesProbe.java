package org.wasmandroid.uismoke;

import android.app.Activity;
import android.app.ActivityOptions;
import android.graphics.ColorMatrix;
import android.graphics.Rect;
import android.os.VibrationEffect;
import android.preference.CheckBoxPreference;
import android.preference.PreferenceManager;
import android.preference.PreferenceScreen;
import android.transition.AutoTransition;
import android.view.ContextThemeWrapper;
import android.view.LayoutInflater;
import android.view.View;
import android.webkit.MimeTypeMap;

import org.xmlpull.v1.XmlPullParser;
import org.xmlpull.v1.XmlPullParserFactory;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.ObjectInputStream;
import java.io.ObjectOutputStream;
import java.io.StringReader;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.FloatBuffer;
import java.nio.IntBuffer;
import java.text.AttributedCharacterIterator;
import java.text.AttributedString;
import java.text.ChoiceFormat;
import java.util.BitSet;
import java.util.Stack;

final class UpstreamPackagesProbe {
    private UpstreamPackagesProbe() {}

    private static void check(boolean condition, String operation) {
        if (!condition) throw new IllegalStateException(operation);
    }

    static void verifyLibcore() throws Exception {
        Stack<String> stack = new Stack<>();
        stack.push("first");
        stack.push("second");
        check(stack.search("first") == 2 && "second".equals(stack.pop())
                && "first".equals(stack.peek()), "AOSP Stack retains insertion order");
        BitSet bits = new BitSet();
        bits.set(129);
        check(bits.cardinality() == 1 && bits.nextSetBit(0) == 129, "BitSet grows for a distant bit");

        ByteBuffer bytes = ByteBuffer.allocate(24).order(ByteOrder.LITTLE_ENDIAN);
        bytes.position(4);
        IntBuffer ints = bytes.asIntBuffer();
        ints.put(0x01020304).put(700);
        check(bytes.getInt(4) == 0x01020304 && bytes.get(4) == 4, "IntBuffer shares storage and byte order");
        ints.flip();
        ints.get();
        ints.compact();
        check(ints.position() == 1 && ints.get(0) == 700 && bytes.position() == 4,
                "IntBuffer compacts its view without changing the byte buffer position");
        FloatBuffer floats = FloatBuffer.wrap(new float[] {1.5f, 2.5f});
        check(floats.asReadOnlyBuffer().get(1) == 2.5f, "FloatBuffer keeps array values in read-only views");

        ChoiceFormat choices = new ChoiceFormat(new double[] {0, 1, 2}, new String[] {"none", "one", "many"});
        check("many".equals(choices.format(3)), "NumberFormat formats through an upstream ChoiceFormat");
        AttributedCharacterIterator attributed = new AttributedString("text").getIterator();
        check(attributed.first() == 't' && attributed.last() == 't', "AttributedString supplies an iterator");

        ByteArrayOutputStream data = new ByteArrayOutputStream();
        try (ObjectOutputStream out = new ObjectOutputStream(data)) {
            out.writeInt(2026);
            out.writeUTF("framework");
            out.writeObject("string object");
        }
        try (ObjectInputStream in = new ObjectInputStream(new ByteArrayInputStream(data.toByteArray()))) {
            check(in.readInt() == 2026 && "framework".equals(in.readUTF()), "Object streams preserve block data");
            check("string object".equals(in.readObject()), "Object streams preserve serialized strings");
        }

        XmlPullParser parser = XmlPullParserFactory.newInstance().newPullParser();
        parser.setInput(new StringReader("<event value='ready'/>"));
        check(parser.nextTag() == XmlPullParser.START_TAG && "event".equals(parser.getName())
                && "ready".equals(parser.getAttributeValue(null, "value")), "XML pull factory uses the upstream parser");
        check("RUNNABLE".equals(Thread.State.RUNNABLE.name()), "Thread.State resolves beside the boot Thread");
    }

    static void verifyFramework(Activity activity) throws Exception {
        ColorMatrix color = new ColorMatrix();
        color.setScale(0.5f, 0.75f, 1f, 1f);
        check(color.getArray()[0] == 0.5f && color.getArray()[6] == 0.75f, "ColorMatrix applies channel scales");
        AutoTransition transition = new AutoTransition();
        check(transition.getTransitionCount() == 3, "AutoTransition creates its upstream child transitions");
        check("image/png".equals(MimeTypeMap.getSingleton().getMimeTypeFromExtension("png")), "MIME type lookup");

        Rect bounds = new Rect(1, 2, 21, 42);
        ActivityOptions options = ActivityOptions.makeBasic().setLaunchBounds(bounds);
        check(bounds.equals(new ActivityOptions(options.toBundle()).getLaunchBounds()),
                "ActivityOptions round-trips launch bounds");
        check(VibrationEffect.createOneShot(40, VibrationEffect.DEFAULT_AMPLITUDE).getDuration() == 40,
                "VibrationEffect preserves a one-shot duration");

        var themed = new ContextThemeWrapper(activity, android.R.style.Theme_Material_Light);
        LayoutInflater inflater = LayoutInflater.from(themed);
        for (String name : new String[] {
                "android.widget.AdapterViewFlipper", "android.widget.Chronometer", "android.widget.NumberPicker",
                "android.widget.SearchView", "android.widget.RatingBar",
                "android.widget.TextClock", "android.widget.VideoView", "android.opengl.GLSurfaceView"}) {
            View widget = inflater.createView(name, null, null);
            check(widget.getClass().getName().equals(name), "Inflate " + name);
        }
        PreferenceManager manager = new PreferenceManager(activity, 100);
        PreferenceScreen screen = manager.createPreferenceScreen(themed);
        CheckBoxPreference preference = new CheckBoxPreference(themed);
        preference.setKey("toggle");
        check(screen.addPreference(preference) && screen.findPreference("toggle") == preference,
                "PreferenceScreen finds a real child preference");
        for (String name : new String[] {
                "android.view.PixelCopy$OnPixelCopyFinishedListener", "android.widget.CalendarView",
                "java.nio.MappedByteBuffer", "javax.xml.transform.Transformer",
                "javax.microedition.khronos.opengles.GL10"}) {
            check(Class.forName(name, false, activity.getClassLoader()).getName().equals(name), "Link " + name);
        }
    }
}
