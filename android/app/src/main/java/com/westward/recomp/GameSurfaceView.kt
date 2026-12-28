package com.westward.recomp

import android.content.Context
import android.text.InputType
import android.util.AttributeSet
import android.view.KeyEvent
import android.view.SurfaceView
import android.view.inputmethod.BaseInputConnection
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.InputConnection

/**
 * Fullscreen SurfaceView hosting the GLES2 presentation layer plus a lightweight
 * IME InputConnection so Android soft keyboard input flows directly into Westward's
 * UIEditBox text fields (profile creation, save names, etc.).
 */
class GameSurfaceView @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null
) : SurfaceView(context, attrs) {

    var numericMode: Boolean = false
    var onImeChar: ((Int) -> Unit)? = null
    var onImeKey: ((Int, Boolean) -> Unit)? = null
    var onImeDone: (() -> Unit)? = null

    init {
        isFocusable = true
        isFocusableInTouchMode = true
    }

    override fun onCheckIsTextEditor(): Boolean = true

    override fun onCreateInputConnection(outAttrs: EditorInfo): InputConnection {
        outAttrs.inputType = if (numericMode) {
            InputType.TYPE_CLASS_NUMBER
        } else {
            InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
        }
        outAttrs.imeOptions = EditorInfo.IME_ACTION_DONE or
            EditorInfo.IME_FLAG_NO_EXTRACT_UI or
            EditorInfo.IME_FLAG_NO_FULLSCREEN

        return object : BaseInputConnection(this, false) {
            override fun commitText(text: CharSequence?, newCursorPosition: Int): Boolean {
                if (text != null) {
                    for (ch in text) {
                        val code = ch.code
                        if (code == '\n'.code || code == '\r'.code) {
                            sendVkTap(0x0D) // VK_RETURN
                            onImeDone?.invoke()
                        } else if (code in 0x20..0x7E) {
                            onImeChar?.invoke(code)
                        }
                    }
                }
                return true
            }

            override fun deleteSurroundingText(beforeLength: Int, afterLength: Int): Boolean {
                val count = beforeLength.coerceAtLeast(1)
                repeat(count) { sendVkTap(0x08) } // VK_BACK
                return true
            }

            override fun performEditorAction(editorAction: Int): Boolean {
                sendVkTap(0x0D) // VK_RETURN
                onImeDone?.invoke()
                return true
            }

            override fun sendKeyEvent(event: KeyEvent): Boolean {
                val down = event.action == KeyEvent.ACTION_DOWN
                if (event.action == KeyEvent.ACTION_DOWN || event.action == KeyEvent.ACTION_UP) {
                    when (event.keyCode) {
                        KeyEvent.KEYCODE_DEL -> {
                            onImeKey?.invoke(0x08, down)
                            return true
                        }
                        KeyEvent.KEYCODE_ENTER, KeyEvent.KEYCODE_NUMPAD_ENTER -> {
                            onImeKey?.invoke(0x0D, down)
                            if (!down) onImeDone?.invoke()
                            return true
                        }
                        KeyEvent.KEYCODE_ESCAPE -> {
                            onImeKey?.invoke(0x1B, down)
                            return true
                        }
                        else -> {
                            if (down) {
                                val u = event.unicodeChar
                                if (u in 0x20..0x7E) {
                                    onImeChar?.invoke(u)
                                    return true
                                }
                            }
                        }
                    }
                }
                return super.sendKeyEvent(event)
            }
        }
    }

    private fun sendVkTap(vk: Int) {
        onImeKey?.invoke(vk, true)
        onImeKey?.invoke(vk, false)
    }
}
