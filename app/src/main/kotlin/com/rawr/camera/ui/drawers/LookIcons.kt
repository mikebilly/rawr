package com.rawr.camera.ui.drawers

import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.graphics.vector.addPathNodes
import androidx.compose.ui.unit.dp

// Material "undo" and "redo" (Apache 2.0, the same set as the rest of the icons), as plain 24 dp vectors.
internal val UndoIcon: ImageVector = ImageVector.Builder("Undo", 24.dp, 24.dp, 24f, 24f).addPath(
    pathData = addPathNodes("M12.5,8c-2.65,0 -5.05,0.99 -6.9,2.6L2,7v9h9l-3.62,-3.62c1.39,-1.16 3.16,-1.88 5.12,-1.88 3.54,0 6.55,2.31 7.6,5.5l2.37,-0.78C21.08,11.03 17.15,8 12.5,8z"),
    fill = SolidColor(Color.Black)
).build()

internal val RedoIcon: ImageVector = ImageVector.Builder("Redo", 24.dp, 24.dp, 24f, 24f).addPath(
    pathData = addPathNodes("M18.4,10.6C16.55,8.99 14.15,8 11.5,8c-4.65,0 -8.58,3.03 -9.96,7.22L3.9,16c1.05,-3.19 4.05,-5.5 7.6,-5.5 1.95,0 3.73,0.72 5.12,1.88L13,16h9V7l-3.6,3.6z"),
    fill = SolidColor(Color.Black)
).build()
