package io.github.aalc.android.app.ui.theme

import android.app.Activity
import android.os.Build
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Shapes
import androidx.compose.material3.darkColorScheme
import androidx.compose.material3.dynamicDarkColorScheme
import androidx.compose.material3.dynamicLightColorScheme
import androidx.compose.material3.lightColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.Immutable
import androidx.compose.runtime.ReadOnlyComposable
import androidx.compose.runtime.SideEffect
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalView
import androidx.compose.ui.unit.dp
import androidx.core.view.WindowCompat

/**
 * Semantic extended color tokens for status badges, cards, chips, and diagnostic logs
 * that adapt cleanly across both Light and Dark system themes.
 */
@Immutable
data class AalcColors(
    val isDark: Boolean,
    val success: Color,
    val onSuccess: Color,
    val successContainer: Color,
    val onSuccessContainer: Color,
    val warning: Color,
    val onWarning: Color,
    val warningContainer: Color,
    val onWarningContainer: Color,
    val danger: Color,
    val onDanger: Color,
    val dangerContainer: Color,
    val onDangerContainer: Color,
    val info: Color,
    val onInfo: Color,
    val infoContainer: Color,
    val onInfoContainer: Color,
    val cardBorder: Color,
    val chipBg: Color,
    val mutedText: Color,
    val offlineDot: Color,
    val logBg: Color,
    val logText: Color,
    val logBorder: Color,
    val logWarn: Color,
    val logError: Color,
    val logInfo: Color,
    val tapRipple: Color,
) {
    // Compatibility aliases for existing call sites
    val interruptRed: Color get() = danger
    val onInterruptRed: Color get() = onDanger
}

private val DarkExtendedColors = AalcColors(
    isDark = true,
    success = Color(0xFF4ADE80),
    onSuccess = Color(0xFF052E16),
    successContainer = Color(0xFF144229),
    onSuccessContainer = Color(0xFFBBF7D0),
    warning = Color(0xFFF2C14E),
    onWarning = Color(0xFF281A00),
    warningContainer = Color(0xFF422C06),
    onWarningContainer = Color(0xFFFDE68A),
    danger = Color(0xFFD94B4B),
    onDanger = Color(0xFFFFFFFF),
    dangerContainer = Color(0xFF541B1D),
    onDangerContainer = Color(0xFFFECACA),
    info = Color(0xFF7CB2FA),
    onInfo = Color(0xFF07254E),
    infoContainer = Color(0xFF193052),
    onInfoContainer = Color(0xFFD3E4FF),
    cardBorder = Color(0xFF292D38),
    chipBg = Color(0xFF222630),
    mutedText = Color(0xFFA7AEBE),
    offlineDot = Color(0xFF6B7280),
    logBg = Color(0xFF0C0E12),
    logText = Color(0xFFDCE0EA),
    logBorder = Color(0xFF232732),
    logWarn = Color(0xFFF2C14E),
    logError = Color(0xFFF87171),
    logInfo = Color(0xFF7CB2FA),
    tapRipple = Color(0xFFF2C14E),
)

private val LightExtendedColors = AalcColors(
    isDark = false,
    success = Color(0xFF15803D),
    onSuccess = Color(0xFFFFFFFF),
    successContainer = Color(0xFFDCFCE7),
    onSuccessContainer = Color(0xFF14532D),
    warning = Color(0xFFB45309),
    onWarning = Color(0xFFFFFFFF),
    warningContainer = Color(0xFFFEF3C7),
    onWarningContainer = Color(0xFF78350F),
    danger = Color(0xFFB93232),
    onDanger = Color(0xFFFFFFFF),
    dangerContainer = Color(0xFFFEE2E2),
    onDangerContainer = Color(0xFF7F1D1D),
    info = Color(0xFF1D4ED8),
    onInfo = Color(0xFFFFFFFF),
    infoContainer = Color(0xFFDBEAFE),
    onInfoContainer = Color(0xFF1E3A8A),
    cardBorder = Color(0xFFDFDCD4),
    chipBg = Color(0xFFEFECE5),
    mutedText = Color(0xFF5A5F6D),
    offlineDot = Color(0xFF8B919E),
    logBg = Color(0xFFF1EFE9),
    logText = Color(0xFF242730),
    logBorder = Color(0xFFDDD9D0),
    logWarn = Color(0xFF9A5B00),
    logError = Color(0xFFB91C1C),
    logInfo = Color(0xFF1E40AF),
    tapRipple = Color(0xFFE5A93C),
)

val LocalAalcColors = staticCompositionLocalOf { DarkExtendedColors }

// Kept as alias for any existing references
val LocalAalcStatusColors = LocalAalcColors

private val AalcDarkColorScheme = darkColorScheme(
    primary = Color(0xFFE5A93C),
    onPrimary = Color(0xFF261800),
    primaryContainer = Color(0xFF473108),
    onPrimaryContainer = Color(0xFFFDE0A3),
    secondary = Color(0xFF8AB4F8),
    onSecondary = Color(0xFF062E6F),
    secondaryContainer = Color(0xFF1E3252),
    onSecondaryContainer = Color(0xFFD3E3FD),
    tertiary = Color(0xFFD94B4B),
    onTertiary = Color(0xFFFFFFFF),
    tertiaryContainer = Color(0xFF4F181A),
    onTertiaryContainer = Color(0xFFFFDAD8),
    error = Color(0xFFF26B6B),
    onError = Color(0xFF440B0E),
    errorContainer = Color(0xFF5C191D),
    onErrorContainer = Color(0xFFFFDADA),
    background = Color(0xFF111216),
    onBackground = Color(0xFFF2F3F7),
    surface = Color(0xFF181A20),
    onSurface = Color(0xFFF2F3F7),
    surfaceVariant = Color(0xFF20232B),
    onSurfaceVariant = Color(0xFFA7AEBE),
    surfaceContainerLowest = Color(0xFF0C0D10),
    surfaceContainerLow = Color(0xFF15171C),
    surfaceContainer = Color(0xFF181A20),
    surfaceContainerHigh = Color(0xFF20232B),
    surfaceContainerHighest = Color(0xFF282C36),
    outline = Color(0xFF393E4B),
    outlineVariant = Color(0xFF292D38),
)

private val AalcLightColorScheme = lightColorScheme(
    primary = Color(0xFF9E6408),
    onPrimary = Color(0xFFFFFFFF),
    primaryContainer = Color(0xFFFCE6BE),
    onPrimaryContainer = Color(0xFF3A2200),
    secondary = Color(0xFF2563EB),
    onSecondary = Color(0xFFFFFFFF),
    secondaryContainer = Color(0xFFDBEAFE),
    onSecondaryContainer = Color(0xFF1E3A8A),
    tertiary = Color(0xFFB93232),
    onTertiary = Color(0xFFFFFFFF),
    tertiaryContainer = Color(0xFFFCDAD8),
    onTertiaryContainer = Color(0xFF5F1313),
    error = Color(0xFFBA2D2D),
    onError = Color(0xFFFFFFFF),
    errorContainer = Color(0xFFFEE2E2),
    onErrorContainer = Color(0xFF7F1D1D),
    background = Color(0xFFF7F5F0),
    onBackground = Color(0xFF1B1C20),
    surface = Color(0xFFFFFFFF),
    onSurface = Color(0xFF1B1C20),
    surfaceVariant = Color(0xFFEFECE5),
    onSurfaceVariant = Color(0xFF5A5F6D),
    surfaceContainerLowest = Color(0xFFFFFFFF),
    surfaceContainerLow = Color(0xFFFBF9F6),
    surfaceContainer = Color(0xFFF3F0EA),
    surfaceContainerHigh = Color(0xFFEBE7DF),
    surfaceContainerHighest = Color(0xFFE3DFD6),
    outline = Color(0xFFC5C0B5),
    outlineVariant = Color(0xFFDFDCD4),
)

private val AalcShapes = Shapes(
    extraSmall = RoundedCornerShape(6.dp),
    small = RoundedCornerShape(10.dp),
    medium = RoundedCornerShape(14.dp),
    large = RoundedCornerShape(18.dp),
    extraLarge = RoundedCornerShape(24.dp),
)

object AalcTheme {
    val colors: AalcColors
        @Composable
        @ReadOnlyComposable
        get() = LocalAalcColors.current
}

@Composable
fun AalcTheme(
    darkTheme: Boolean = isSystemInDarkTheme(),
    dynamicColor: Boolean = false,
    content: @Composable () -> Unit,
) {
    val context = LocalContext.current
    val colorScheme = when {
        dynamicColor && Build.VERSION.SDK_INT >= Build.VERSION_CODES.S -> {
            if (darkTheme) dynamicDarkColorScheme(context) else dynamicLightColorScheme(context)
        }
        darkTheme -> AalcDarkColorScheme
        else -> AalcLightColorScheme
    }
    val extendedColors = if (darkTheme) DarkExtendedColors else LightExtendedColors

    val view = LocalView.current
    if (!view.isInEditMode) {
        SideEffect {
            val window = (view.context as? Activity)?.window ?: return@SideEffect
            val insetsController = WindowCompat.getInsetsController(window, view)
            insetsController.isAppearanceLightStatusBars = !darkTheme
            insetsController.isAppearanceLightNavigationBars = !darkTheme
        }
    }

    CompositionLocalProvider(LocalAalcColors provides extendedColors) {
        MaterialTheme(
            colorScheme = colorScheme,
            shapes = AalcShapes,
            content = content,
        )
    }
}
