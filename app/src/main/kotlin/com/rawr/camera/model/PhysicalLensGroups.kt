package com.rawr.camera.model

internal data class PhysicalLensGroup(
    val id: String,
    val label: String,
    val lenses: List<LensCapability>
) {
    fun preferenceKey(cameraProfileId: String): String = "$cameraProfileId/$id"

    fun representative(
        selectedLensId: String,
        cameraProfileId: String,
        preferredVariants: Map<String, String>
    ): LensCapability =
        lenses.firstOrNull { it.id == selectedLensId }
            ?: preferredVariants[preferenceKey(cameraProfileId)]?.let { saved -> lenses.firstOrNull { it.id == saved } }
            ?: lenses.firstOrNull { lens ->
                val framing = lens.profileFraming()
                framing != null && preferredVariants["$cameraProfileId/${framing.id}"] == lens.id
            }
            ?: lenses.first()
}

// The old per-framing preferences used these IDs. Labels are now only used for
// display and reading those saved choices when no hardware-group choice exists.
private data class ProfileFraming(val id: String, val label: String)

private val ExplicitMillimeters = Regex("""^(\d+(?:\.\d+)?)\s*mm(?=\s|$)""", RegexOption.IGNORE_CASE)
private val CompactMillimeters = Regex("""^(?:[DLHFQZ])?([1-9]\d{1,2})$""", RegexOption.IGNORE_CASE)
private val ProfileZoom = Regex("""^[FH]?(\d+(?:\.\d+)?)\s*[x×][FH]?(?=\s|$)""", RegexOption.IGNORE_CASE)
// Older profile labels use "0.6 Normal" or "H0.6" with no zoom suffix.
private val DecimalZoom = Regex("""^[FH]?(\d+\.\d+)(?=\s|$)""", RegexOption.IGNORE_CASE)
private val FrontCamera = Regex("""\b(front|selfie)\b""", RegexOption.IGNORE_CASE)
private val CompactCrop = Regex("""^Z\d+$""", RegexOption.IGNORE_CASE)

private fun LensCapability.profileFraming(): ProfileFraming? {
    val name = displayName.trim()
    val front = FrontCamera.containsMatchIn(name)
    val label = name.replace(FrontCamera, "").trim()
    val millimeters = ExplicitMillimeters.find(label) ?: CompactMillimeters.matchEntire(label)
    val zoom = ProfileZoom.find(label) ?: DecimalZoom.find(label)
    val value = (millimeters ?: zoom)?.groupValues?.get(1)
        ?.toBigDecimalOrNull()?.stripTrailingZeros()?.toPlainString()
        ?: return null
    if (value == "0") return null

    val facing = if (front) "front:" else ""
    val unit = if (millimeters != null) "mm" else "zoom"
    val suffix = if (millimeters != null) " mm" else "×"
    return ProfileFraming("$facing$unit:$value", "$value$suffix" + if (front) " front" else "")
}

/** Group variants by the camera they stream from, in profile order. */
internal fun physicalLensGroups(lenses: List<LensCapability>): List<PhysicalLensGroup> =
    lenses.groupBy { lens ->
        val cameraId = lens.physicalCameraId.ifBlank { lens.cameraId }
        if (cameraId.isBlank()) "lens:${lens.id}" else "camera:$cameraId"
    }.map { (id, variants) ->
        val labels = variants.filterNot { CompactCrop.matches(it.displayName.trim()) }
            .mapNotNull { it.profileFraming()?.label }
            .distinct()
        val title = labels.singleOrNull() ?: if (variants.size == 1) variants.first().displayName else "Lens variants"
        PhysicalLensGroup(id, title, variants)
    }

/** Every lens on its own, in rail order: the rail shows each variant as its own button instead of one per camera. */
internal fun List<PhysicalLensGroup>.separated(): List<PhysicalLensGroup> =
    flatMap { group -> if (group.lenses.size <= 1) listOf(group) else group.lenses.map { PhysicalLensGroup("lens:${it.id}", it.displayName, listOf(it)) } }
