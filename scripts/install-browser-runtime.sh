#!/bin/sh
set -eux

apk add --no-cache \
    tigervnc webkit2gtk-6.0 gtk4.0 \
    font-dejavu xkeyboard-config libxkbcommon

rm -rf /usr/lib/gallium-pipe /usr/lib/libLLVM.so* /usr/lib/libgallium-*.so

rm -f /usr/bin/vncserver /usr/bin/vncpasswd /usr/bin/vncconfig /usr/bin/x0vncserver
rm -rf /usr/lib/perl5 /usr/share/perl5

rm -rf /usr/lib/girepository-1.0 /usr/share/gir-1.0

rm -rf /usr/lib/gstreamer-1.0 /usr/lib/libgtk-3.so*

rm -rf /usr/lib/pkgconfig /usr/share/pkgconfig /usr/share/man /usr/share/doc \
       /usr/share/aclocal /usr/share/gtk-doc

find /usr/share/fonts/dejavu -type f \
    ! -name "DejaVuSans.ttf" ! -name "DejaVuSans-Bold.ttf" \
    ! -name "DejaVuSansMono.ttf" ! -name "DejaVuSansMono-Bold.ttf" \
    ! -name "DejaVuSerif.ttf" -delete

cd /usr/lib
rm -f libx265.so* libSvtAv1Enc.so* libSPIRV-Tools*.so* libopenal.so* libspandsp.so* \
      libdirectfb-*.so* lib++dfb-*.so* libdirect-*.so* libfusion-*.so* \
      libOpenEXR*.so* libIex-*.so* libIlmThread-*.so* libImath-*.so* \
      libsrt.so* libde265.so* libtheora*.so* libvorbisenc.so* libvorbisfile.so* \
      libmodplug.so* libdvdcss.so* libdvdnav.so* libdvdread.so* libdc1394.so* libraw1394.so* \
      libmp3lame.so* libfaac*.so* libfaad*.so* libFLAC.so* libsndfile.so* libass.so* librtmp.so* \
      libldacBT_*.so* libfreeaptx.so* libsrtp2.so* libcdda_*.so* libgomp.so* \
      libflite_cmu_us_kal16.so* libflite_cmu_time_awb.so* libflite_cmu_grapheme_*.so* libflite_cmu_indic_*.so* \
      libgstcodecparsers-1.0.so* libgstvulkan-1.0.so* libgstadaptivedemux-1.0.so* libgstmse-1.0.so* \
      libgsthip.so* libgstcuda-1.0.so* libgstmpegts-1.0.so* libgstwebrtc-1.0.so* libgstva-1.0.so* \
      libgstdxva-1.0.so* libgstwayland-1.0.so* libgstanalytics-1.0.so* libgstplayer-1.0.so* \
      libgstbadaudio-1.0.so* libgstphotography-1.0.so* libgstbasecamerabinsrc-1.0.so* \
      libgstinsertbin-1.0.so* libgsturidownloader-1.0.so* libgstisoff-1.0.so* libgstsctp-1.0.so*
cd /
