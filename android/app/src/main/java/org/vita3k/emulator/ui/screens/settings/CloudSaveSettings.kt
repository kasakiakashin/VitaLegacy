package org.vita3k.emulator.ui.screens.settings

import android.content.ActivityNotFoundException
import android.content.Intent
import android.net.Uri
import android.widget.Toast
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.withContext
import org.vita3k.emulator.CloudSignInService
import org.vita3k.emulator.NativeLib
import org.vita3k.emulator.R
import java.text.DateFormat
import java.util.Date

private data class CloudUiState(
    val authState: Int = 1,
    val phase: Int = 0,
    val uploaded: Int = 0,
    val downloaded: Int = 0,
    val enabled: Boolean = false,
    val account: String = "",
    val authError: String = "",
    val syncError: String = "",
    val finishedAt: Long = 0
)

private fun readCloudState(): CloudUiState {
    val s = NativeLib.cloudGetState()
    val d = NativeLib.cloudGetDetails()
    return CloudUiState(
        authState = s.getOrElse(0) { 1 },
        phase = s.getOrElse(1) { 0 },
        uploaded = s.getOrElse(2) { 0 },
        downloaded = s.getOrElse(3) { 0 },
        enabled = s.getOrElse(4) { 0 } != 0,
        account = d.getOrElse(0) { "" },
        authError = d.getOrElse(1) { "" },
        syncError = d.getOrElse(2) { "" },
        finishedAt = d.getOrElse(3) { "0" }.toLongOrNull() ?: 0
    )
}

/** Google Drive cloud saves: connect an account, turn sync on, and sync on demand. */
@Composable
internal fun CloudSaveSettingsCard(onShowHelp: (SettingsHelpEntry) -> Unit) {
    val context = LocalContext.current
    var state by remember { mutableStateOf(CloudUiState()) }
    var refreshTick by remember { mutableStateOf(0) }

    LaunchedEffect(refreshTick) {
        while (true) {
            state = withContext(Dispatchers.IO) { runCatching { readCloudState() }.getOrDefault(state) }
            if (state.authState != 2) {
                CloudSignInService.stop(context)
            }
            delay(1000)
        }
    }

    fun refresh() {
        refreshTick++
    }

    SettingsSectionCard(
        title = stringResource(R.string.cloud_saves_title),
        summary = stringResource(R.string.cloud_saves_desc),
        help = null,
        onShowHelp = onShowHelp
    ) {
        val statusText = when (state.authState) {
            0 -> stringResource(R.string.cloud_not_configured)
            2 -> stringResource(R.string.cloud_waiting_browser)
            3 -> stringResource(R.string.cloud_signed_in_as, state.account)
            else -> if (state.authError.isNotBlank()) {
                stringResource(R.string.cloud_signin_failed, state.authError)
            } else {
                stringResource(R.string.cloud_signed_out)
            }
        }
        Text(text = statusText, style = MaterialTheme.typography.bodyMedium)

        when (state.authState) {
            1 -> FilledTonalButton(
                onClick = {
                    val url = NativeLib.cloudStartSignIn()
                    if (url.isNotBlank()) {
                        CloudSignInService.start(context)
                        try {
                            context.startActivity(
                                Intent(Intent.ACTION_VIEW, Uri.parse(url)).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                            )
                        } catch (_: ActivityNotFoundException) {
                            NativeLib.cloudCancelSignIn()
                            CloudSignInService.stop(context)
                            Toast.makeText(context, R.string.cloud_no_browser, Toast.LENGTH_LONG).show()
                        }
                    }
                    refresh()
                },
                modifier = Modifier.fillMaxWidth()
            ) { Text(stringResource(R.string.cloud_connect)) }

            2 -> OutlinedButton(
                onClick = {
                    NativeLib.cloudCancelSignIn()
                    CloudSignInService.stop(context)
                    refresh()
                },
                modifier = Modifier.fillMaxWidth()
            ) { Text(stringResource(R.string.cloud_cancel)) }

            3 -> {
                SettingsToggleRow(
                    title = stringResource(R.string.cloud_enable),
                    checked = state.enabled,
                    onCheckedChange = { enabled ->
                        NativeLib.cloudSetEnabled(enabled)
                        refresh()
                    },
                    onShowHelp = onShowHelp
                )
                if (state.enabled) {
                    val phaseText = when (state.phase) {
                        2 -> stringResource(R.string.cloud_status_syncing)
                        3 -> stringResource(
                            R.string.cloud_status_done,
                            DateFormat.getTimeInstance(DateFormat.SHORT).format(Date(state.finishedAt * 1000)),
                            state.uploaded,
                            state.downloaded
                        )
                        4 -> stringResource(R.string.cloud_status_failed, state.syncError)
                        else -> stringResource(R.string.cloud_status_idle)
                    }
                    Text(
                        text = phaseText,
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant
                    )
                }
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(12.dp)
                ) {
                    FilledTonalButton(
                        onClick = {
                            NativeLib.cloudSyncNow()
                            refresh()
                        },
                        enabled = state.enabled && state.phase != 2,
                        modifier = Modifier.weight(1f)
                    ) { Text(stringResource(R.string.cloud_sync_now)) }
                    OutlinedButton(
                        onClick = {
                            NativeLib.cloudSignOut()
                            refresh()
                        },
                        modifier = Modifier.weight(1f)
                    ) { Text(stringResource(R.string.cloud_disconnect)) }
                }
            }
        }
    }
}
