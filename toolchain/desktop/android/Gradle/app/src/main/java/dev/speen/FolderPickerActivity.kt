package dev.speen

import android.app.Activity
import android.app.AlertDialog
import android.content.ActivityNotFoundException
import android.content.Context
import android.content.Intent
import android.os.Build
import android.os.Bundle
import android.os.Environment
import android.provider.DocumentsContract
import android.widget.Toast
import java.io.File

/* Hosts the system's folder picker apart from the app, which closes once
 * its window is covered; the pick is kept and the app started again.
 * Native code turns the pick into a local folder, see android::picked_directory */
class FolderPickerActivity : Activity() {
    companion object {
        private const val PICK_TREE = 4101
        private const val PICK_FILES = 4102
        const val PREFERENCES = "pickedFolder"
        const val TREE = "tree"
        const val PATH = "path" /*!< A folder picked by path, before Lollipop */
        const val FILES = "files" /*!< Files picked one by one, where no folder could be */
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        if(savedInstanceState != null)
            return
        /* No system folder picker before Lollipop, but storage is readable by path */
        if(Build.VERSION.SDK_INT < Build.VERSION_CODES.LOLLIPOP) {
            val saved = getSharedPreferences(PREFERENCES, Context.MODE_PRIVATE).getString(PATH, null)
            browse(saved?.let { File(it) }?.takeIf { it.isDirectory }
                ?: Environment.getExternalStorageDirectory())
            return
        }
        /* Some stripped-down systems have no folder picker */
        try {
            startActivityForResult(pickIntent(), PICK_TREE)
        } catch(e: ActivityNotFoundException) {
            startActivityForResult(filesIntent(), PICK_FILES)
        }
    }

    private fun browse(dir: File) {
        val children = dir.listFiles { file -> file.isDirectory && !file.isHidden }
            ?.sortedBy { it.name.lowercase() } ?: emptyList()
        val parent = dir.parentFile?.takeIf { it.canRead() }
        val names = listOfNotNull(parent?.let { ".." }) + children.map { it.name }
        AlertDialog.Builder(this)
            .setTitle(dir.path)
            .setItems(names.toTypedArray()) { _, which ->
                browse(if(parent != null && which == 0) parent else children[which - if(parent != null) 1 else 0])
            }
            .setPositiveButton("Use this folder") { _, _ ->
                getSharedPreferences(PREFERENCES, Context.MODE_PRIVATE).edit()
                    .putString(PATH, dir.path).remove(TREE).remove(FILES).commit()
                restartApp()
            }
            .setOnCancelListener { restartApp() }
            .show()
    }

    private fun restartApp() {
        startActivity(Intent(this, CoffeeNativeActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_CLEAR_TOP))
        finish()
    }

    /* Opened at the top of internal storage: its default, the recent files,
     * lists no folders to pick */
    private fun pickIntent() = Intent(Intent.ACTION_OPEN_DOCUMENT_TREE).apply {
        putExtra("android.content.extra.SHOW_ADVANCED", true)
        if(Build.VERSION.SDK_INT >= Build.VERSION_CODES.O)
            putExtra(DocumentsContract.EXTRA_INITIAL_URI, DocumentsContract.buildDocumentUri(
                "com.android.externalstorage.documents", "primary:"))
    }

    /* Some pickers will not hand out a folder: the files themselves */
    private fun filesIntent() = Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
        addCategory(Intent.CATEGORY_OPENABLE)
        type = "*/*"
        putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true)
    }

    @Deprecated("Deprecated in Java")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        val preferences = getSharedPreferences(PREFERENCES, Context.MODE_PRIVATE)
        val tree = data?.data
        if(requestCode == PICK_TREE && resultCode == RESULT_OK && tree != null) {
            contentResolver.takePersistableUriPermission(tree, Intent.FLAG_GRANT_READ_URI_PERMISSION)
            preferences.edit().putString(TREE, tree.toString()).remove(FILES).remove(PATH).commit()
        } else if(requestCode == PICK_TREE) {
            Toast.makeText(this, "Then pick the files themselves",
                Toast.LENGTH_LONG).show()
            startActivityForResult(filesIntent(), PICK_FILES)
            return
        } else if(requestCode == PICK_FILES && resultCode == RESULT_OK && data != null) {
            val clip = data.clipData
            val files = if(clip != null) (0 until clip.itemCount).map { clip.getItemAt(it).uri }
                        else listOfNotNull(data.data)
            for(file in files)
                contentResolver.takePersistableUriPermission(file, Intent.FLAG_GRANT_READ_URI_PERMISSION)
            if(files.isNotEmpty())
                preferences.edit().putStringSet(FILES, files.map { it.toString() }.toSet())
                    .remove(TREE).remove(PATH).commit()
        }
        restartApp()
    }
}
