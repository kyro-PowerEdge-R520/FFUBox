package org.ffubox.app

import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.safeDrawingPadding
import androidx.compose.ui.Modifier
import org.ffubox.app.ui.FFUBoxApp
import org.ffubox.app.ui.MetroColors
import org.ffubox.app.ui.MetroTheme

class MainActivity : ComponentActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableEdgeToEdge()
        setContent {
            MetroTheme {
                Box(
                    modifier = Modifier
                        .fillMaxSize()
                        .background(MetroColors.Background)
                        .safeDrawingPadding()
                ) {
                    FFUBoxApp()
                }
            }
        }
    }
}
