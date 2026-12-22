package local.lapcast.shortcut;

import android.app.Activity;
import android.content.ActivityNotFoundException;
import android.content.Intent;
import android.os.Bundle;
import android.widget.Toast;

/** Home-screen icon that opens the Android Miracast receiver, which has no TV icon of its own. */
public class Open extends Activity {
    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        String receiver = "io.github.panictitan.miracast";
        try {
            startActivity(new Intent(Intent.ACTION_MAIN)
                    .setClassName(receiver, receiver + ".MainActivity")
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
        } catch (ActivityNotFoundException e) {
            Toast.makeText(this, "The receiver isn't installed. On the PC, run: lapcast onn", Toast.LENGTH_LONG).show();
        }
        finish();
    }
}
