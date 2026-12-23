package dev.speen

import android.annotation.SuppressLint
import android.app.NativeActivity
import android.content.Context
import android.content.Intent
import android.net.Uri
import android.content.pm.PackageManager
import android.graphics.PixelFormat
import android.os.Build
import android.os.Bundle
import android.provider.DocumentsContract
import android.provider.OpenableColumns
import android.view.Surface
import android.view.SurfaceControl
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.ViewGroup
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.view.inputmethod.InputMethodManager
import java.io.File
import java.util.ArrayDeque
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit

@Suppress("DEPRECATION")
class CoffeeNativeActivity : NativeActivity() {
    companion object {
        /* Outlives the activity, as native code does */
        @Volatile private var pickGeneration = 0
    }

    fun loadIfExists(libname: String) {
        try {
            System.loadLibrary(libname)
        } catch(_: UnsatisfiedLinkError) {}
    }

    fun libraryName(): String? {
        return packageManager
                .getActivityInfo(this.componentName, PackageManager.GET_META_DATA)
                .metaData
                .getString("android.app.lib_name");
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        pickGeneration++
        loadIfExists("openal")
        try {
            super.onCreate(savedInstanceState);
        } catch (e: Exception)
        {
            System.err.println("Loading failed: ${e.message}");
            System.err.println("Reloading with verbose output");
            libraryName()?.let { it: String ->
                System.loadLibrary(it)
            }
        }

        window.decorView.setOnSystemUiVisibilityChangeListener {
            makeFullscreen();
        };

        makeFullscreen();
    }

    /* ---- A folder of the user's choosing, see FolderPickerActivity ---- */

    /* Called from native code: the system's folder picker */
    fun pickDirectory() = runOnUiThread {
        startActivity(Intent(this, FolderPickerActivity::class.java))
    }

    /* Called from native code: moves on with every start, as a pick restarts the activity */
    fun pickedGeneration(): Int = pickGeneration

    /* Called from native code: a folder picked by path, or empty */
    fun pickedPath(): String = picks().getString(FolderPickerActivity.PATH, null) ?: ""

    /* Called from native code: the picked documents opened, name and descriptor in turn.
     * Native code owns the descriptors */
    fun openPickedDocuments(): Array<String> = try {
        pickedDocuments().flatMap { (name, document) ->
            val fd = contentResolver.openFileDescriptor(document, "r")?.detachFd()
            if(fd != null) listOf(name, fd.toString()) else emptyList()
        }.toTypedArray()
    } catch(e: Exception) {
        System.err.println("Picked documents unreadable: ${e.message}")
        emptyArray()
    }

    private fun picks() = getSharedPreferences(FolderPickerActivity.PREFERENCES, Context.MODE_PRIVATE)

    /* A folder's children, or files picked one by one */
    private fun pickedDocuments(): List<Pair<String, Uri>> {
        val tree = picks().getString(FolderPickerActivity.TREE, null)?.let { Uri.parse(it) }
        if(tree == null) {
            val files = picks().getStringSet(FolderPickerActivity.FILES, null) ?: emptySet()
            if(files.isNotEmpty())
                System.err.println("Files picked one by one: files added later, like textures.bxtp, need a folder picked")
            return files.mapNotNull { item ->
                val file = Uri.parse(item)
                contentResolver.query(file, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { rows ->
                    if(rows.moveToFirst()) rows.getString(0)?.let { it to file } else null
                }
            }
        }
        val children = DocumentsContract.buildChildDocumentsUriUsingTree(
            tree, DocumentsContract.getTreeDocumentId(tree))
        val out = mutableListOf<Pair<String, Uri>>()
        contentResolver.query(children, arrayOf(
            DocumentsContract.Document.COLUMN_DOCUMENT_ID,
            DocumentsContract.Document.COLUMN_DISPLAY_NAME,
            DocumentsContract.Document.COLUMN_MIME_TYPE), null, null, null)?.use { rows ->
            while(rows.moveToNext()) {
                if(rows.getString(2) == DocumentsContract.Document.MIME_TYPE_DIR)
                    continue
                val name = rows.getString(1) ?: continue
                out += name to DocumentsContract.buildDocumentUriUsingTree(tree, rows.getString(0))
            }
        }
        return out
    }

    private val textEvents = ArrayDeque<String>()
    private var textView: TextInputView? = null

    private fun inputMethods() =
        getSystemService(Context.INPUT_METHOD_SERVICE) as InputMethodManager

    /* Called from native code: soft keyboard and input method on our editor */
    fun startTextInput() = runOnUiThread {
        val view = textView ?: TextInputView(this) { event ->
            synchronized(textEvents) { textEvents.add(event) }
        }.also {
            addContentView(it, ViewGroup.LayoutParams(1, 1))
            textView = it
        }
        view.requestFocus()
        view.post { inputMethods().showSoftInput(view, 0) }
    }

    fun stopTextInput() = runOnUiThread {
        val view = textView ?: return@runOnUiThread
        inputMethods().hideSoftInputFromWindow(view.windowToken, 0)
        view.clearFocus()
        inputMethods().restartInput(view)
        synchronized(textEvents) { textEvents.clear() }
    }

    /* Called from native code until empty: "w" + text written, "e" + the
     * composition, as UTF-16. Never null, jnipp throws on a null array */
    fun pollTextInput(): CharArray =
        synchronized(textEvents) { textEvents.poll() }?.toCharArray() ?: CharArray(0)

    private var hdrView: SurfaceView? = null

    /* Called from native code: an extended-range SurfaceView over the window,
     * as NativeActivity's own surface cannot be told its scRGB highlights pass
     * SDR white. Its SurfaceControl holds the buffers, unlike a Surface made
     * from a SurfaceControl of our own. Blocks until the surface exists; null
     * before API 34, and reflection keeps older SDKs building */
    fun hdrSurface(width: Int, height: Int, headroom: Float): Surface? {
        if (Build.VERSION.SDK_INT < 34)
            return null
        val ready = CountDownLatch(1)
        var surface: Surface? = null
        runOnUiThread {
            hdrView?.let { (it.parent as? ViewGroup)?.removeView(it) }
            val view = SurfaceView(this)
            view.setZOrderOnTop(true)
            view.holder.setFormat(PixelFormat.RGBA_F16)
            view.holder.addCallback(object : SurfaceHolder.Callback {
                override fun surfaceCreated(holder: SurfaceHolder) {
                    extendRange(view, headroom)
                    surface = holder.surface
                    ready.countDown()
                }
                override fun surfaceChanged(holder: SurfaceHolder, format: Int, w: Int, h: Int) =
                    extendRange(view, headroom)
                override fun surfaceDestroyed(holder: SurfaceHolder) {}
            })
            addContentView(view, ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT))
            hdrView = view
        }
        if (!ready.await(2, TimeUnit.SECONDS)) {
            System.err.println("HDR surface did not appear")
            return null
        }
        requestHdrHeadroom(headroom)
        return surface
    }

    private fun extendRange(view: SurfaceView, headroom: Float) {
        /* The view's own SurfaceControl only parents its buffer layer; this
         * reaches the buffer layer itself (API 35) */
        try {
            view.javaClass
                .getMethod("setDesiredHdrHeadroom", Float::class.javaPrimitiveType)
                .invoke(view, headroom)
            System.err.println("HDR: SurfaceView headroom requested")
        } catch (e: ReflectiveOperationException) {
            System.err.println("HDR: no SurfaceView headroom: ${e.message}")
        }
        try {
            val transaction = SurfaceControl.Transaction()
            SurfaceControl.Transaction::class.java
                .getMethod(
                    "setExtendedRangeBrightness",
                    SurfaceControl::class.java,
                    Float::class.javaPrimitiveType,
                    Float::class.javaPrimitiveType)
                .invoke(transaction, view.surfaceControl, headroom, headroom)
            transaction.apply()
        } catch (e: ReflectiveOperationException) {
            System.err.println("HDR range unavailable: ${e.message}")
        }
    }

    /* The display manager grants headroom by window as well */
    private fun requestHdrHeadroom(headroom: Float) {
        if (Build.VERSION.SDK_INT < 35)
            return
        runOnUiThread {
            try {
                window.javaClass
                    .getMethod("setDesiredHdrHeadroom", Float::class.javaPrimitiveType)
                    .invoke(window, headroom)
            } catch (e: ReflectiveOperationException) {
                System.err.println("HDR headroom request failed: ${e.message}")
            }
        }
    }

    /* Called from native code: the headroom the display gives now (API 34) */
    fun hdrSdrRatio(): Float {
        if (Build.VERSION.SDK_INT < 34)
            return 1f
        return try {
            val display = windowManager.defaultDisplay
            display.javaClass.getMethod("getHdrSdrRatio").invoke(display) as Float
        } catch (e: ReflectiveOperationException) {
            1f
        }
    }

    /* The SurfaceView follows the window's layout */
    fun resizeHdrSurface(width: Int, height: Int) {}

    fun releaseHdrSurface() = runOnUiThread {
        val view = hdrView ?: return@runOnUiThread
        (view.parent as? ViewGroup)?.removeView(view)
        hdrView = null
    }

    @SuppressLint("ObsoleteSdkInt")
    fun makeFullscreen() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.JELLY_BEAN) {
            window.setFlags(
                    WindowManager.LayoutParams.FLAG_FULLSCREEN,
                    WindowManager.LayoutParams.FLAG_FULLSCREEN);
            window.decorView.systemUiVisibility = View.STATUS_BAR_HIDDEN;
        } else if(Build.VERSION.SDK_INT <= Build.VERSION_CODES.KITKAT) {
            window.decorView.systemUiVisibility = View.SYSTEM_UI_FLAG_FULLSCREEN or
                    View.SYSTEM_UI_FLAG_LOW_PROFILE;
        } else if(Build.VERSION.SDK_INT < Build.VERSION_CODES.R) {
            window.decorView.systemUiVisibility = View.SYSTEM_UI_FLAG_FULLSCREEN or
                    View.SYSTEM_UI_FLAG_HIDE_NAVIGATION or
                    View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY or
                    View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN or
                    View.SYSTEM_UI_FLAG_LAYOUT_STABLE;
        } else if(Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            window.insetsController?.systemBarsBehavior =
                    WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            window.insetsController?.hide(WindowInsets.Type.statusBars());
            window.insetsController?.hide(WindowInsets.Type.navigationBars());
        }
    }
}
