package com.youkong.voiceintercom;

import org.junit.Test;
import static org.junit.Assert.assertEquals;

public class AudioPeerTest {
    @Test public void updatesAudioPacketTimeWithoutChangingTheRestOfTheDescription() {
        String header = "v=0\r\nm=audio 50000 UDP/TLS/RTP/SAVPF 111\r\n";
        String media = "a=mid:0\r\na=rtpmap:111 opus/48000/2\r\na=maxptime:60\r\n"
                + "a=candidate:1 1 udp 100 192.0.2.1 50000 typ relay\r\n";
        assertEquals(header + "a=ptime:40\r\n" + media,
                AudioPeer.withVoicePacketTime(header + media + "a=ptime:20\r\n"));
    }

    @Test public void respectsPeerPacketTimeLimitsAndLeavesMixedMediaAlone() {
        String audio = "v=0\nm=audio 50000 UDP/TLS/RTP/SAVPF 111\na=mid:0\n";
        String limited = audio + "a=maxptime:20\n";
        String mixed = audio + "m=video 50002 UDP/TLS/RTP/SAVPF 96\na=mid:1\n";
        assertEquals(limited, AudioPeer.withVoicePacketTime(limited));
        assertEquals(mixed, AudioPeer.withVoicePacketTime(mixed));
    }
}
