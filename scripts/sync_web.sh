#!/bin/bash

# .\scripts\sync_web.sh release-v6.0.3 /path/to/Community
web_tag_file="$(pwd)/web_sync_tag"

if [ -z "$1" ]; then
    web_branch="release-v6.0.3"
else
    web_branch="$1"
fi

if [ -z "$2" ]; then
    web_root="$(pwd)/Community/"
else
    web_root="$2"
fi

# if [ -z "$3" ]; then
#     cp_branch="feature/syncweb"
# else
#     cp_tmpval="$3"
#     cp_branch="${cp_tmpval#origin/}"
# fi

cp_source="$(pwd)"
echo "web_root=$web_root"
echo "cp_source=$cp_source"

if [ ! -d "$web_root" ]; then
    echo "$web_root not exist"
    exit 1
fi

# 定义源目录和目标目录
sync_target_dir="$cp_source/resources/web/homepage"

# 读取 web repo 版本
if [ -f "$web_tag_file" ]; then
    WEB_TAG_NUM=$(<"$web_tag_file")
else
    WEB_TAG_NUM=0
fi

echo "CP_RESET"
cd "$cp_source" || exit


# web repo start
echo "WEB_REPO start"
echo "curwebdir=$web_root"
cd "$web_root" || exit
web_root="$(pwd)"
sync_source_dir="$web_root/Community/dist"


# 获取 git rev-list 的输出
GIT_COUNT=$(git rev-list HEAD --count) || exit 1
echo "Git count: $GIT_COUNT"
echo "Web tag num: $WEB_TAG_NUM"

if [ "$GIT_COUNT" -eq "$WEB_TAG_NUM" ]; then
    echo "Count is equal to $WEB_TAG_NUM, need not to run web build."
    SYNC_WEB=true
else
    echo "Count is not equal to $WEB_TAG_NUM"
    SYNC_WEB=false
fi

echo "Installing Web dependencies"
if [ "$SYNC_WEB" = false ]; then
    npm --prefix "$web_root/Community" install --include=dev || exit 1
fi
npm --prefix "$web_root/shared" install --include=dev || exit 1
npm --prefix "$web_root/DMgr" install --include=dev || exit 1
npm --prefix "$web_root/SendToPrinterPage" install --include=dev || exit 1
npm --prefix "$web_root/FilamentManager" ci --include=dev || exit 1

echo "Running Web unit tests"
npm --prefix "$web_root/shared" test || exit 1
npm --prefix "$web_root/DMgr" test || exit 1
npm --prefix "$web_root/SendToPrinterPage" test || exit 1
npm --prefix "$web_root/FilamentManager" test || exit 1

if [ "$SYNC_WEB" = false ]; then
    # run web build
    cd "$web_root/Community" || exit
    rm -rf "$sync_source_dir"
    npm run po2json || exit 1
    npm run build-win || exit 1
    echo "Community build finished"
fi

# copy start
echo "SYNC_WEB Start"

if [ ! -d "$sync_source_dir" ]; then
    echo "$sync_source_dir not exist"
    exit 1
fi

echo "copy start"
rm -f "$sync_target_dir/assets/*.js"
rm -f "$sync_target_dir/assets/*.css"
cp -R "$sync_source_dir/"* "$sync_target_dir/" || exit 1
echo "copy end"

echo "start DMgr"
sync_source_dir="$web_root/DMgr/dist"
sync_target_dir="$cp_source/resources/web/deviceMgr"
if [ "$SYNC_WEB" = false ]; then
    # run web build
    cd "$web_root/DMgr" || exit
    rm -rf "$sync_source_dir"
    npm run po2json || exit 1
    npm run build || exit 1
    echo "npm run release end"
fi
rm -f "$sync_target_dir/assets/*.js"
cp -R "$sync_source_dir/"* "$sync_target_dir/" || exit 1

echo "start sendpage"
sync_source_dir="$web_root/SendToPrinterPage/dist"
sync_target_dir="$cp_source/resources/web/sendToPrinterPage"
if [ "$SYNC_WEB" = false ]; then
    # run web build
    cd "$web_root/SendToPrinterPage" || exit
    rm -rf "$sync_source_dir"
    npm run po2json || exit 1
    npm run build || exit 1
    echo "npm run release end"
fi
rm -f "$sync_target_dir/assets/*.js"
cp -R "$sync_source_dir/"* "$sync_target_dir/" || exit 1

echo "start FilamentManager"
sync_source_dir="$web_root/FilamentManager/dist"
sync_target_dir="$cp_source/resources/web/filamentManager"
cd "$web_root/FilamentManager" || exit 1
npm run po2json || exit 1
npm run build || exit 1

if [ ! -f "$sync_source_dir/index.html" ]; then
    echo "$sync_source_dir/index.html not exist"
    exit 1
fi
mkdir -p "$sync_target_dir" || exit 1
rm -f "$sync_target_dir"/assets/*.js "$sync_target_dir"/assets/*.css || exit 1
cp -R "$sync_source_dir/"* "$sync_target_dir/" || exit 1

echo "$GIT_COUNT" > "$web_tag_file" || exit 1
echo "finish"
