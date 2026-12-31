package ru.aniparser.core

import org.json.JSONObject

internal object Policy {
    init { System.loadLibrary("aniparser_policy") }
    private external fun evaluate(bytes: ByteArray): ByteArray

    fun decide(operation: String, data: JSONObject): JSONObject =
        JSONObject(evaluate(data.put("op", operation).toString().toByteArray()).decodeToString())

    fun avatar(width: Int, height: Int) =
        decide("avatar", JSONObject().put("width", width).put("height", height))
}
