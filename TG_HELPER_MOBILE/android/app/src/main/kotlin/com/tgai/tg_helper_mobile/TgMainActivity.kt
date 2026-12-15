
package com.tgai.tg_helper_mobile

import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.Matrix
import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaFormat
import android.content.ContentValues
import android.media.MediaMuxer
import android.os.Build
import android.os.Environment
import android.provider.MediaStore
import io.flutter.embedding.android.FlutterActivity
import io.flutter.embedding.engine.FlutterEngine
import io.flutter.plugin.common.MethodChannel
import java.io.BufferedInputStream
import java.io.BufferedOutputStream
import java.io.DataInputStream
import java.io.DataOutputStream
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream

/**
 * Hosts the Flutter view and exposes the native helpers: MJPEG -> MP4 conversion and gallery publishing.
 *
 * The camera frames arrive as JPEG, and a phone gallery needs H.264 in an MP4 container. MediaCodec already has a
 * hardware encoder, so the conversion runs on the device without a bundled ffmpeg.
 *
 * Long recordings (~50 MB, several minutes) used to crash with OutOfMemoryError because the whole file, every JPEG
 * frame and every encoded sample were held in the Java heap at the same time. The conversion now streams:
 *   1. frames are pulled from the file one at a time,
 *   2. each frame is encoded immediately,
 *   3. encoded samples are spilled to a temporary file,
 *   4. the muxer copies the spilled samples into the MP4.
 * Peak heap stays at a single frame plus a couple of codec buffers.
 */
class TgMainActivity : FlutterActivity() {
    private fun startLinkService() {
        try {
            val intent = android.content.Intent(this, TgLinkService::class.java)
            if (android.os.Build.VERSION.SDK_INT >= android.os.Build.VERSION_CODES.O) {
                startForegroundService(intent)
            } else {
                startService(intent)
            }
            android.util.Log.i("TgMainActivity", "link service requested")
        } catch (e: Throwable) {
            android.util.Log.e("TgMainActivity", "link service failed: ${e.message}")
        }
    }

    override fun onCreate(savedInstanceState: android.os.Bundle?) {
        super.onCreate(savedInstanceState)
        startLinkService()
    }

    override fun configureFlutterEngine(flutterEngine: FlutterEngine) {
        super.configureFlutterEngine(flutterEngine)
        MethodChannel(flutterEngine.dartExecutor.binaryMessenger, "tg.bg")
            .setMethodCallHandler { call, result ->
                val action = call.argument<String>("action") ?: call.method
                val intent = android.content.Intent(this, TgLinkService::class.java)
                if (action == "stop") {
                    intent.action = TgLinkService.ACTION_STOP
                    startService(intent)
                } else {
                    if (android.os.Build.VERSION.SDK_INT >= android.os.Build.VERSION_CODES.O) {
                        startForegroundService(intent)
                    } else {
                        startService(intent)
                    }
                }
                result.success(true)
            }
        MethodChannel(flutterEngine.dartExecutor.binaryMessenger, "tg.mp4")
            .setMethodCallHandler { call, result ->
                val inPath = call.argument<String>("inPath")
                val outPath = call.argument<String>("outPath")
                val fps = call.argument<Int>("fps") ?: 10
                val pcmPath = call.argument<String>("pcmPath")
                if (call.method == "publish") {
                    val display = call.argument<String>("name") ?: "TG_helper"
                    val kind = call.argument<String>("kind") ?: "video"
                    val mime = call.argument<String>("mime") ?: "video/mp4"
                    if (inPath == null) {
                        result.error("args", "missing inPath", null)
                        return@setMethodCallHandler
                    }
                    Thread {
                        try {
                            val uri = publish(inPath, display, kind, mime)
                            runOnUiThread { result.success(uri) }
                        } catch (e: Throwable) {
                            runOnUiThread { result.error("publish", e.message ?: "failed", null) }
                        }
                    }.start()
                    return@setMethodCallHandler
                }
                if (call.method != "convert" || inPath == null || outPath == null) {
                    result.notImplemented()
                    return@setMethodCallHandler
                }
                Thread {
                    try {
                        val frames = convert(File(inPath), outPath, fps, pcmPath)
                        runOnUiThread { result.success(frames) }
                    } catch (e: Throwable) {
                        runOnUiThread { result.error("convert", e.message ?: "failed", null) }
                    }
                }.start()
            }
    }

    /** Copy a finished file into the system gallery. Files in Android/data are invisible to the gallery, so the only
     *  way for the picture to show up in Photos is to register it through MediaStore. */
    private fun publish(inPath: String, name: String, kind: String, mime: String): String {
        val values = ContentValues().apply {
            put(MediaStore.MediaColumns.DISPLAY_NAME, name)
            put(MediaStore.MediaColumns.MIME_TYPE, mime)
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                val dir = if (kind == "image") Environment.DIRECTORY_PICTURES else Environment.DIRECTORY_MOVIES
                put(MediaStore.MediaColumns.RELATIVE_PATH, "$dir/TGHelper")
            }
        }
        val collection = if (kind == "image") {
            MediaStore.Images.Media.EXTERNAL_CONTENT_URI
        } else {
            MediaStore.Video.Media.EXTERNAL_CONTENT_URI
        }
        val uri = contentResolver.insert(collection, values)
            ?: throw IllegalStateException("MediaStore rejected the entry")
        contentResolver.openOutputStream(uri)?.use { out ->
            File(inPath).inputStream().use { it.copyTo(out) }
        } ?: throw IllegalStateException("cannot open output stream")
        return uri.toString()
    }

    /** Pulls one JPEG (SOI..EOI) at a time out of a concatenated MJPEG file without loading the file. */
    private class JpegReader(file: File) {
        private val input = BufferedInputStream(FileInputStream(file), 1 shl 16)
        private val frame = java.io.ByteArrayOutputStream(256 * 1024)

        /** Returns the next complete JPEG, or null at end of file. */
        fun next(): ByteArray? {
            var prev = -1
            while (true) {
                val b = input.read()
                if (b < 0) return null
                if (prev == 0xFF && b == 0xD8) {
                    frame.reset()
                    frame.write(0xFF)
                    frame.write(0xD8)
                    break
                }
                prev = b
            }
            var prev2 = -1
            while (true) {
                val b = input.read()
                if (b < 0) return null
                frame.write(b)
                if (prev2 == 0xFF && b == 0xD9) {
                    return frame.toByteArray()
                }
                prev2 = b
                if (frame.size() > 8 * 1024 * 1024) {
                    throw IllegalStateException("frame too large, file is not MJPEG")
                }
            }
        }

        fun close() {
            try {
                input.close()
            } catch (_: Throwable) {
            }
        }
    }

    private fun argbToNv12(src: IntArray, dst: ByteArray, w: Int, h: Int) {
        var y = 0
        for (j in 0 until h) {
            for (i in 0 until w) {
                val c = src[j * w + i]
                val r = (c shr 16) and 0xFF
                val g = (c shr 8) and 0xFF
                val b = c and 0xFF
                var luma = (66 * r + 129 * g + 25 * b + 128 shr 8) + 16
                if (luma < 0) luma = 0
                if (luma > 255) luma = 255
                dst[y++] = luma.toByte()
            }
        }
        var uv = w * h
        var j = 0
        while (j < h) {
            var i = 0
            while (i < w) {
                var uSum = 0
                var vSum = 0
                for (dy in 0 until 2) {
                    for (dx in 0 until 2) {
                        val c = src[(j + dy) * w + (i + dx)]
                        val r = (c shr 16) and 0xFF
                        val g = (c shr 8) and 0xFF
                        val b = c and 0xFF
                        uSum += (-38 * r - 74 * g + 112 * b + 128 shr 8) + 128
                        vSum += (112 * r - 94 * g - 18 * b + 128 shr 8) + 128
                    }
                }
                dst[uv++] = (uSum / 4).toByte()
                dst[uv++] = (vSum / 4).toByte()
                i += 2
            }
            j += 2
        }
    }

    /** Encoded samples spilled to disk: [size:int][pts:long][flags:int][data]. */
    private class Spill(file: File) {
        val out = DataOutputStream(BufferedOutputStream(FileOutputStream(file), 1 shl 16))
        var count = 0

        fun write(data: ByteArray, pts: Long, flags: Int) {
            out.writeInt(data.size)
            out.writeLong(pts)
            out.writeInt(flags)
            out.write(data)
            count++
        }

        fun close() {
            out.flush()
            out.close()
        }
    }

    private class SpillReader(file: File) {
        private val input = DataInputStream(BufferedInputStream(FileInputStream(file), 1 shl 16))

        /** Returns null at end of file. */
        fun next(): Triple<ByteArray, Long, Int>? {
            val size = try {
                input.readInt()
            } catch (_: Throwable) {
                return null
            }
            if (size <= 0) return null
            val pts = input.readLong()
            val flags = input.readInt()
            val data = ByteArray(size)
            input.readFully(data)
            return Triple(data, pts, flags)
        }

        fun close() {
            try {
                input.close()
            } catch (_: Throwable) {
            }
        }
    }

    private fun drainToSpill(codec: MediaCodec, spill: Spill, end: Boolean, onFormat: (MediaFormat) -> Unit) {
        val info = MediaCodec.BufferInfo()
        while (true) {
            val idx = codec.dequeueOutputBuffer(info, if (end) 10000 else 0)
            if (idx == MediaCodec.INFO_TRY_AGAIN_LATER) {
                if (!end) return
            } else if (idx == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                onFormat(codec.outputFormat)
            } else if (idx >= 0) {
                val buf = codec.getOutputBuffer(idx)
                if (buf != null && info.size > 0 && (info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG) == 0) {
                    val data = ByteArray(info.size)
                    buf.position(info.offset)
                    buf.get(data)
                    spill.write(data, info.presentationTimeUs, info.flags)
                }
                codec.releaseOutputBuffer(idx, false)
                if ((info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) return
            }
        }
    }

    private fun encodeVideoToSpill(reader: JpegReader, firstFrame: ByteArray, w: Int, h: Int, fps: Int,
                                   spill: Spill): MediaFormat {
        val format = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, w, h).apply {
            setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420SemiPlanar)
            setInteger(MediaFormat.KEY_BIT_RATE, 4_000_000)
            setInteger(MediaFormat.KEY_FRAME_RATE, fps)
            setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1)
        }
        val codec = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_VIDEO_AVC)
        codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
        codec.start()
        var outFormat: MediaFormat? = null
        val yuv = ByteArray(w * h * 3 / 2)
        val pixels = IntArray(w * h)
        val matrix = Matrix().apply { postRotate(90f) }

        fun feed(jpg: ByteArray, index: Int) {
            val raw = BitmapFactory.decodeByteArray(jpg, 0, jpg.size) ?: return
            val rotated = Bitmap.createBitmap(raw, 0, 0, raw.width, raw.height, matrix, true)
            val scaled = if (rotated.width == w && rotated.height == h) rotated else Bitmap.createScaledBitmap(rotated, w, h, true)
            scaled.getPixels(pixels, 0, w, 0, 0, w, h)
            argbToNv12(pixels, yuv, w, h)
            val inIdx = codec.dequeueInputBuffer(10000)
            if (inIdx >= 0) {
                codec.getInputBuffer(inIdx)?.let { inBuf ->
                    inBuf.clear()
                    inBuf.put(yuv)
                    codec.queueInputBuffer(inIdx, 0, yuv.size, (index * 1_000_000L) / fps, 0)
                }
            }
            if (rotated !== raw) rotated.recycle()
            raw.recycle()
            drainToSpill(codec, spill, false) { outFormat = it }
        }

        var index = 0
        feed(firstFrame, index)
        index++
        while (true) {
            val jpg = reader.next() ?: break
            feed(jpg, index)
            index++
        }
        val inIdx = codec.dequeueInputBuffer(20000)
        if (inIdx >= 0) {
            codec.queueInputBuffer(inIdx, 0, 0, (index * 1_000_000L) / fps, MediaCodec.BUFFER_FLAG_END_OF_STREAM)
        }
        drainToSpill(codec, spill, true) { outFormat = it }
        codec.stop()
        codec.release()
        require(outFormat != null) { "video encoder produced no format" }
        require(spill.count > 0) { "video encoder produced nothing" }
        return outFormat!!
    }

    private fun encodeAudioToSpill(pcm: File, rate: Int, spill: Spill): MediaFormat {
        val format = MediaFormat.createAudioFormat(MediaFormat.MIMETYPE_AUDIO_AAC, rate, 1).apply {
            setInteger(MediaFormat.KEY_AAC_PROFILE, MediaCodecInfo.CodecProfileLevel.AACObjectLC)
            setInteger(MediaFormat.KEY_BIT_RATE, 64_000)
            setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, 16384)
        }
        val codec = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_AUDIO_AAC)
        codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
        codec.start()
        var outFormat: MediaFormat? = null
        val chunk = 1024
        val bytes = ByteArray(chunk * 2)
        var samplesFed = 0L
        BufferedInputStream(FileInputStream(pcm), 1 shl 16).use { input ->
            while (true) {
                val n = input.read(bytes)
                if (n <= 0) break
                val idx = codec.dequeueInputBuffer(10000)
                if (idx < 0) continue
                val buf = codec.getInputBuffer(idx) ?: continue
                buf.clear()
                buf.put(bytes, 0, n)
                codec.queueInputBuffer(idx, 0, n, samplesFed * 1_000_000L / rate, 0)
                samplesFed += (n / 2).toLong()
                drainToSpill(codec, spill, false) { outFormat = it }
            }
        }
        val idx = codec.dequeueInputBuffer(20000)
        if (idx >= 0) {
            codec.queueInputBuffer(idx, 0, 0, samplesFed * 1_000_000L / rate, MediaCodec.BUFFER_FLAG_END_OF_STREAM)
        }
        drainToSpill(codec, spill, true) { outFormat = it }
        codec.stop()
        codec.release()
        require(outFormat != null) { "audio encoder produced no format" }
        return outFormat!!
    }

    private fun convert(input: File, outPath: String, fps: Int, pcmPath: String?): Int {
        val reader = JpegReader(input)
        val first = reader.next() ?: throw IllegalStateException("no frames in file")
        val probe = BitmapFactory.decodeByteArray(first, 0, first.size)
            ?: throw IllegalStateException("cannot decode first frame")
        val w = probe.width and 0x7FFE
        val h = probe.height and 0x7FFE
        probe.recycle()

        val videoSpillFile = File(cacheDir, "tg_video.spill")
        val audioSpillFile = File(cacheDir, "tg_audio.spill")
        val videoSpill = Spill(videoSpillFile)
        val videoFormat: MediaFormat
        var frames = 0
        try {
            videoFormat = encodeVideoToSpill(reader, first, w, h, fps, videoSpill)
            frames = videoSpill.count
        } finally {
            reader.close()
            videoSpill.close()
        }

        var audioSpill: Spill? = null
        var audioFormat: MediaFormat? = null
        if (pcmPath != null && pcmPath.isNotEmpty() && File(pcmPath).length() > 0) {
            try {
                val spill = Spill(audioSpillFile)
                audioSpill = spill
                audioFormat = encodeAudioToSpill(File(pcmPath), 16000, spill)
            } catch (_: Throwable) {
                audioSpill = null
                audioFormat = null
            } finally {
                audioSpill?.close()
            }
        }

        val muxer = MediaMuxer(outPath, MediaMuxer.OutputFormat.MUXER_OUTPUT_MPEG_4)
        try {
            val vTrack = muxer.addTrack(videoFormat)
            val aTrack = if (audioFormat != null) muxer.addTrack(audioFormat) else -1
            muxer.start()
            val info = MediaCodec.BufferInfo()
            val vr = SpillReader(videoSpillFile)
            try {
                while (true) {
                    val s = vr.next() ?: break
                    info.set(0, s.first.size, s.second, s.third)
                    muxer.writeSampleData(vTrack, java.nio.ByteBuffer.wrap(s.first), info)
                }
            } finally {
                vr.close()
            }
            if (aTrack >= 0) {
                val ar = SpillReader(audioSpillFile)
                try {
                    while (true) {
                        val s = ar.next() ?: break
                        info.set(0, s.first.size, s.second, s.third)
                        muxer.writeSampleData(aTrack, java.nio.ByteBuffer.wrap(s.first), info)
                    }
                } finally {
                    ar.close()
                }
            }
            muxer.stop()
        } finally {
            muxer.release()
            videoSpillFile.delete()
            audioSpillFile.delete()
        }
        return frames
    }
}
