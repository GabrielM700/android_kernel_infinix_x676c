# configura e compila o Panfrost OpenGL (arvore tensor-g1-proot-gpu)
cd /home/claude/mz
S=tensor-g1-proot-gpu
if [ ! -d hostp/meson-info ]; then
PATH=/usr/bin:$PATH meson setup hostp $S --native-file native.ini --buildtype=release -Dplatforms= -Dgallium-drivers= -Dvulkan-drivers= -Dtools=panfrost -Dopengl=false -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dgles1=disabled -Dgles2=disabled -Dllvm=enabled -Dmesa-clc=enabled -Dinstall-mesa-clc=true -Dprecomp-compiler=enabled -Dinstall-precomp-compiler=true -Dgallium-rusticl=false -Dpanfrost-rust=false -Dbuild-tests=false -Dlibunwind=disabled -Dlmsensors=disabled -Dzstd=disabled || exit 1
fi
T=$(ninja -C hostp -t targets all | sed -n 's/^\(src\/[^:]*\/\(mesa_clc\|vtn_bindgen2\|panfrost_compile\)\): .*/\1/p' | sort -u); echo "alvos $T"
ninja -C hostp $T || exit 2
mkdir -p tools-p; for t in $T; do cp hostp/$t tools-p/; done
export PATH=/home/claude/mz/tools-p:$PATH
if [ ! -d bp/meson-info ]; then
meson setup bp $S --native-file native.ini --cross-file cross.ini --buildtype=release --prefix=/opt/panfrost-kbase --libdir=lib -Db_ndebug=true -Dbuild-tests=false -Ddisplay-info=disabled -Degl=enabled -Degl-native-platform=x11 -Denable-glcpp-tests=false -Dgallium-drivers=panfrost,softpipe -Dgbm=enabled -Dgles1=enabled -Dgles2=enabled -Dglvnd=disabled -Dglx=dri -Dmesa-clc=system -Dprecomp-compiler=system -Dlibunwind=disabled -Dlmsensors=disabled -Dllvm=disabled -Dopengl=true -Dpanfrost-kmds=panthor,kbase -Dpanfrost-rust=false -Dplatforms=x11 -Dvulkan-drivers= -Dgallium-rusticl=false -Dzstd=disabled || exit 3
fi
ninja -C bp
