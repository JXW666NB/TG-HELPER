
package com.tgai.tg_helper_mobile

import android.graphics.Bitmap
import android.graphics.BitmapFactory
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
import java.io.File

/**
 * Hosts the Flutter view and exposes one native helper: turning the recorded MJPEG file into a real MP4.
 *
 * The camera frames arrive as JPEG, and a phone gallery needs H.264 in an MP4 container. MediaCodec already has a
 * hardware encoder, so the conversion runs on the device without adding a bundled ffmpeg.
 */
class TgMainActivity : FlutterActivity() {
    override fun configureFlutterEngine(flutterEngine: FlutterEngine) {
        super.configureFlutterEngine(flutterEngine)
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
                        val frames = convert(File(inPath).readBytes(), outPath, fps, pcmPath)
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

    private fun splitJpeg(data: ByteArray): MutableList<ByteArray> {
        val frames = mutableListOf<ByteArray>()
        var i = 0
        var start = -1
        while (i < data.size - 1) {
            if (start < 0) {
                if (data[i] == 0xFF.toByte() && data[i + 1] == 0xD8.toByte()) start = i
            } else if (data[i] == 0xFF.toByte() && data[i + 1] == 0xD9.toByte()) {
                frames.add(data.copyOfRange(start, i + 2))
                start = -1
                i++
            }
            i++
        }
        return frames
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

    private class Sample(val data: ByteArray, val pts: Long, val flags: Int)

    private fun encodeVideo(frames: List<ByteArray>, w: Int, h: Int, fps: Int): Pair<MediaFormat, MutableList<Sample>> {
        val format = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, w, h).apply {
            setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420SemiPlanar)
            setInteger(MediaFormat.KEY_BIT_RATE, 4_000_000)
            setInteger(MediaFormat.KEY_FRAME_RATE, fps)
            setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1)
        }
        val codec = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_VIDEO_AVC)
        codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
        codec.start()
        val out = mutableListOf<Sample>()
        var outFormat: MediaFormat? = null
        val info = MediaCodec.BufferInfo()
        val yuv = ByteArray(w * h * 3 / 2)
        val pixels = IntArray(w * h)

        fun drain(end: Boolean) {
            while (true) {
                val idx = codec.dequeueOutputBuffer(info, if (end) 10000 else 0)
                if (idx == MediaCodec.INFO_TRY_AGAIN_LATER) {
                    if (!end) return
                } else if (idx == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                    outFormat = codec.outputFormat
                } else if (idx >= 0) {
                    val buf = codec.getOutputBuffer(idx)
                    if (buf != null && info.size > 0 && (info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG) == 0) {
                        val data = ByteArray(info.size)
                        buf.position(info.offset)
                        buf.get(data)
                        out.add(Sample(data, info.presentationTimeUs, info.flags))
                    }
                    codec.releaseOutputBuffer(idx, false)
                    if ((info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) return
                }
            }
        }

        var encoded = 0
        for ((i, jpg) in frames.withIndex()) {
            val raw = BitmapFactory.decodeByteArray(jpg, 0, jpg.size) ?: continue
            // The sensor is mounted a quarter turn: the preview rotates it, and the recorded video has to match.
            val rotated = Bitmap.createBitmap(raw, 0, 0, raw.width, raw.height, android.graphics.Matrix().apply { postRotate(90f) }, true)
            val scaled = if (rotated.width == w && rotated.height == h) rotated else Bitmap.createScaledBitmap(rotated, w, h, true)
            scaled.getPixels(pixels, 0, w, 0, 0, w, h)
            argbToNv12(pixels, yuv, w, h)
            val inIdx = codec.dequeueInputBuffer(10000)
            if (inIdx >= 0) {
                codec.getInputBuffer(inIdx)?.let { inBuf ->
                    inBuf.clear()
                    inBuf.put(yuv)
                    codec.queueInputBuffer(inIdx, 0, yuv.size, (i * 1_000_000L) / fps, 0)
                    encoded++
                }
            }
            drain(false)
        }
        val inIdx = codec.dequeueInputBuffer(20000)
        if (inIdx >= 0) {
            codec.queueInputBuffer(inIdx, 0, 0, (frames.size * 1_000_000L) / fps, MediaCodec.BUFFER_FLAG_END_OF_STREAM)
        }
        drain(true)
        codec.stop()
        codec.release()
        require(encoded > 0 && outFormat != null) { "video encoder produced nothing" }
        return Pair(outFormat!!, out)
    }

    private fun encodeAudio(pcm: File, rate: Int): Pair<MediaFormat, MutableList<Sample>> {
        val format = MediaFormat.createAudioFormat(MediaFormat.MIMETYPE_AUDIO_AAC, rate, 1).apply {
            setInteger(MediaFormat.KEY_AAC_PROFILE, MediaCodecInfo.CodecProfileLevel.AACObjectLC)
            setInteger(MediaFormat.KEY_BIT_RATE, 64_000)
            setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, 16384)
        }
        val codec = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_AUDIO_AAC)
        codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
        codec.start()
        val out = mutableListOf<Sample>()
        var outFormat: MediaFormat? = null
        val info = MediaCodec.BufferInfo()
        val input = pcm.inputStream()
        val chunk = 1024
        val bytes = ByteArray(chunk * 2)
        var samplesFed = 0L

        fun drain(end: Boolean) {
            while (true) {
                val idx = codec.dequeueOutputBuffer(info, if (end) 10000 else 0)
                if (idx == MediaCodec.INFO_TRY_AGAIN_LATER) {
                    if (!end) return
                } else if (idx == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                    outFormat = codec.outputFormat
                } else if (idx >= 0) {
                    val buf = codec.getOutputBuffer(idx)
                    if (buf != null && info.size > 0 && (info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG) == 0) {
                        val data = ByteArray(info.size)
                        buf.position(info.offset)
                        buf.get(data)
                        out.add(Sample(data, info.presentationTimeUs, info.flags))
                    }
                    codec.releaseOutputBuffer(idx, false)
                    if ((info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) return
                }
            }
        }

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
            drain(false)
        }
        input.close()
        val idx = codec.dequeueInputBuffer(20000)
        if (idx >= 0) {
            codec.queueInputBuffer(idx, 0, 0, samplesFed * 1_000_000L / rate, MediaCodec.BUFFER_FLAG_END_OF_STREAM)
        }
        drain(true)
        codec.stop()
        codec.release()
        require(outFormat != null) { "audio encoder produced nothing" }
        return Pair(outFormat!!, out)
    }

    private fun convert(data: ByteArray, outPath: String, fps: Int, pcmPath: String?): Int {
        val frames = splitJpeg(data)
        require(frames.isNotEmpty()) { "no frames in file" }
        val first = BitmapFactory.decodeByteArray(frames[0], 0, frames[0].size)
            ?: throw IllegalStateException("cannot decode first frame")
        val w = first.width and 0x7FFE
        val h = first.height and 0x7FFE

        val (videoFormat, videoSamples) = encodeVideo(frames, w, h, fps)
        val audio = pcmPath?.takeIf { it.isNotEmpty() && File(it).length() > 0 }?.let {
            try {
                encodeAudio(File(it), 16000)
            } catch (e: Throwable) {
                null
            }
        }

        val muxer = MediaMuxer(outPath, MediaMuxer.OutputFormat.MUXER_OUTPUT_MPEG_4)
        val vTrack = muxer.addTrack(videoFormat)
        val aTrack = audio?.let { muxer.addTrack(it.first) } ?: -1
        muxer.start()
        fun writeSamples(track: Int, samples: List<Sample>) {
            val info = MediaCodec.BufferInfo()
            for (s in samples) {
                info.set(0, s.data.size, s.pts, s.flags)
                muxer.writeSampleData(track, java.nio.ByteBuffer.wrap(s.data), info)
            }
        }
        writeSamples(vTrack, videoSamples)
        if (aTrack >= 0 && audio != null) {
            writeSamples(aTrack, audio.second)
        }
        muxer.stop()
        muxer.release()
        return frames.size
    }
}
