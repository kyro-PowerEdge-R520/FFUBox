package org.ffubox.app.ui

import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.darkColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.sp

object MetroColors {
    val Background = Color(0xFF000000)
    val Surface = Color(0xFF111111)
    val TileBorder = Color(0xFF222222)
    val Accent = Color(0xFF0078D7)
    val AccentDark = Color(0xFF005A9E)
    val AccentMuted = Color(0xFF003D6B)
    val TextPrimary = Color(0xFFFFFFFF)
    val TextSecondary = Color(0xFFB3B3B3)
    val TextDim = Color(0xFF767676)
    val Success = Color(0xFF107C10)
    val Danger = Color(0xFFE81123)
    val Warning = Color(0xFFFFB900)
}

object MetroTypography {
    val AppKicker = TextStyle(
        color = MetroColors.TextPrimary,
        fontSize = 13.sp,
        fontWeight = FontWeight.SemiBold,
        letterSpacing = 1.6.sp
    )
    val PivotActive = TextStyle(
        color = MetroColors.TextPrimary,
        fontSize = 36.sp,
        fontWeight = FontWeight.Thin,
        letterSpacing = (-0.8).sp
    )
    val PivotInactive = TextStyle(
        color = MetroColors.TextDim,
        fontSize = 36.sp,
        fontWeight = FontWeight.Thin,
        letterSpacing = (-0.8).sp
    )
    val SectionHeader = TextStyle(
        color = MetroColors.Accent,
        fontSize = 18.sp,
        fontWeight = FontWeight.Light,
        letterSpacing = 0.2.sp
    )
    val TileTitle = TextStyle(
        color = MetroColors.TextPrimary,
        fontSize = 20.sp,
        fontWeight = FontWeight.Light
    )
    val TileValue = TextStyle(
        color = MetroColors.TextPrimary,
        fontSize = 14.sp,
        fontWeight = FontWeight.Normal,
        lineHeight = 19.sp
    )
    val TileCaption = TextStyle(
        color = MetroColors.TextPrimary.copy(alpha = 0.85f),
        fontSize = 12.sp,
        fontWeight = FontWeight.Normal
    )
    val MonoLog = TextStyle(
        color = Color(0xFFDDEEFF),
        fontSize = 11.sp,
        lineHeight = 15.sp,
        fontFamily = FontFamily.Monospace
    )
}

private val MetroDarkScheme = darkColorScheme(
    primary = MetroColors.Accent,
    onPrimary = Color.White,
    background = MetroColors.Background,
    onBackground = Color.White,
    surface = MetroColors.Surface,
    onSurface = Color.White
)

@Composable
fun MetroTheme(content: @Composable () -> Unit) {
    MaterialTheme(
        colorScheme = MetroDarkScheme,
        content = content
    )
}
