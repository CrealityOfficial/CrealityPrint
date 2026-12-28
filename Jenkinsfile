pipeline {
    agent { label 'ubuntu' }

    options {
        disableConcurrentBuilds()
        skipDefaultCheckout(true)
        timestamps()
    }

    parameters {
        booleanParam(name: 'BUILD_WIN', defaultValue: true, description: 'Build Windows package')
        booleanParam(name: 'BUILD_LINUX', defaultValue: false, description: 'Build Linux x86_64 AppImage')
        booleanParam(name: 'BUILD_FLATPAK_X86_64', defaultValue: false, description: 'Build Linux x86_64 Flatpak on ubuntu2404')
        booleanParam(name: 'BUILD_FLATPAK_ARM64', defaultValue: false, description: 'Build ARM64 Flatpak on m4_pro using Lima')
        booleanParam(name: 'BUILD_MAC_X86', defaultValue: false, description: 'Build macOS x86_64 package')
        booleanParam(name: 'BUILD_MAC_UNIVERSAL', defaultValue: false, description: 'Build a universal macOS DMG (x86_64 + arm64) on m4_pro')
        booleanParam(name: 'BUILD_MAC_ARM', defaultValue: false, description: 'Build macOS arm64 package')
        booleanParam(name: 'CLEAN_WORKSPACE', defaultValue: false, description: 'Delete Jenkins workspace before checkout')
        booleanParam(name: 'REBUILD_DEPS', defaultValue: false, description: 'Rebuild dependency libraries instead of reusing the current deps directory')
        text(name: 'BRANCH', defaultValue: 'release-261230', description: 'C3DSlicer branch to build')
        text(name: 'TAG_NAME', defaultValue: '8.0.0', description: 'Base version tag')
        choice(name: 'RTYPE', choices: ['Beta', 'Alpha', 'Beta1', 'Beta2', 'Dev', 'Release'], description: 'Release type')
        string(name: 'APP_NAME', defaultValue: 'CrealityPrint', description: 'App name')
        booleanParam(name: 'WEB_SYNC', defaultValue: true, description: 'Sync Community resources by WEB_BRANCH')
        booleanParam(name: 'INCLUDE_UNRELEASED_MODELS', defaultValue: false, description: '包含指定的未发布机型；勾选后 CXY_TOKEN 和 UNRELEASED_MODELS 才会生效')
        string(name: 'UNRELEASED_MODELS', defaultValue: 'F039', description: '未发布机型的 printerIntName，多个型号用英文分号分隔，例如 F039;F040')
        password(name: 'CXY_TOKEN', defaultValue: '', description: '创想云令牌，仅在勾选“包含未发布机型”时使用')
        text(name: 'NOTIFY', defaultValue: '1', description: '1 to enable Feishu notification')
        text(name: 'SLICER_HEADER', defaultValue: '1', description: 'libslicer3r cache flag used by mac packaging')
        text(name: 'SYNCPRESET', defaultValue: '1', description: '1 to generate presets')
        string(name: 'WEB_BRANCH', defaultValue: 'release-261230', description: 'CrealityCommunity branch')
        text(name: 'PACKAGE_TYPE', defaultValue: '0', description: 'Windows only. 0: nsis, 1: zip')
    }

    environment {
        COMMUNITY_REPO = 'ssh://jenkins@172.20.180.12:29418/yanfa4/CrealityCommunity'
        CORE_REPO = 'ssh://jenkins@172.20.180.12:29418/yanfa4/core/C3DSlicer'
        FEISHU_WEBHOOK_CRED = 'creality-release-feishu-webhook'
        OPENCLAW_WEBHOOK_CRED = 'openclaw-webhook'
        WINDOWS_SIGN_SERVICE_URL = 'http://172.20.180.14:3001'
        WINDOWS_DLL_SIGN_CACHE = 'D:\\Jenkins\\cache\\CrealityPrint\\dll-signatures'
        WINDOWS_NINJA_JOBS = '20'
    }

    stages {
        stage('Windows') {
            when {
                beforeAgent true
                expression { params.BUILD_WIN }
            }
            agent { label 'PackageServer_Win' }
            environment {
                QT5_DIR = 'F:\\Qt5.15.2\\lib\\cmake'
            }
            stages {
                stage('Checkout') {
                    steps {
                        script {
                            if (params.CLEAN_WORKSPACE) {
                                deleteDir()
                            }
                        }
                        checkout([
                            $class: 'GitSCM',
                            branches: [[name: "${params.BRANCH}"]],
                            doGenerateSubmoduleConfigurations: false,
                            extensions: [],
                            userRemoteConfigs: [[credentialsId: 'jenkins', url: "${env.CORE_REPO}"]]
                        ])
                        checkout([
                            $class: 'GitSCM',
                            branches: [[name: "${params.WEB_BRANCH}"]],
                            doGenerateSubmoduleConfigurations: false,
                            extensions: [[$class: 'RelativeTargetDirectory', relativeTargetDir: 'Community']],
                            userRemoteConfigs: [[credentialsId: 'jenkins', url: "${env.COMMUNITY_REPO}"]]
                        ])
                    }
                }

                stage('Sync Web Resources') {
                    steps {
                        bat '''
@echo off
if /I not "%WEB_SYNC%"=="true" exit /b 0
echo python
set defult_para_type=Beta
IF /I "%RTYPE%"=="Dev" set defult_para_type=Alpha
IF /I "%RTYPE%"=="Alpha" set defult_para_type=Alpha

rmdir /s /q "%cd%\\resources"
git reset --hard

set web_file=.\\scripts\\sync_web.bat
if exist %web_file% (
    .\\scripts\\sync_web.bat
)
'''
                    }
                }

                stage('Build Package') {
                    steps {
                        script {
                            // Older branches do not clean staged packages for incremental builds.
                            if (!fileExists('scripts/prepare_windows_build.py')) {
                                dir('build_Release') { deleteDir() }
                            }
                            def buildScript = '''
@echo off
setlocal DisableDelayedExpansion
set defult_para_type=Beta
IF /I "%RTYPE%"=="Dev" set defult_para_type=Alpha
IF /I "%RTYPE%"=="Alpha" set defult_para_type=Alpha

IF "%SYNCPRESET%"=="1" (
    set "include_unreleased_models=false"
    set "cxy_token="
    set "unreleased_models="
    IF /I "%INCLUDE_UNRELEASED_MODELS%"=="true" (
        if "%CXY_TOKEN%"=="" (
            echo ERROR: CXY_TOKEN is required when INCLUDE_UNRELEASED_MODELS is enabled
            exit /b 2
        )
        if "%UNRELEASED_MODELS%"=="" (
            echo ERROR: UNRELEASED_MODELS is required when INCLUDE_UNRELEASED_MODELS is enabled
            exit /b 2
        )
        set "include_unreleased_models=true"
        set "cxy_token=%CXY_TOKEN%"
        set "unreleased_models=%UNRELEASED_MODELS%"
    )
    for /f %%i in ('git rev-list HEAD --count') do set PRESET_TAGNUMB=%%i
    setlocal EnableDelayedExpansion
    python .\\scripts\\generate_creality_presets.py -b %defult_para_type% -n "3.0.0" -v "%TAG_NAME%.!PRESET_TAGNUMB!" || exit /b -1
    endlocal
)

echo %PATH%
set "CREALITY_WINDOWS_INCREMENTAL=ON"

set package_name=zip
if "%PACKAGE_TYPE%"=="0" (
    set package_name=package
)

del *.zip
echo start package.bat
.\\scripts\\jenkins_package_build.bat %TAG_NAME% %package_name% %APP_NAME% %RTYPE% || exit /b -1
echo build_steps_end
'''

                            bat buildScript

                            if (fileExists('var.prop')) {
                                readFile('var.prop').split(/\r?\n/).findAll { it?.trim() }.each { line ->
                                    def idx = line.indexOf('=')
                                    if (idx > 0) {
                                        env."${line.substring(0, idx)}" = line.substring(idx + 1)
                                    }
                                }
                            }
                        }
                    }
                }

                stage('Verify Signature And Package Debug Artifacts') {
                    steps {
                        bat '''
@echo off
git log --oneline --since="yesterday" > changes.txt
if "%PACKAGE_TYPE%"=="1" exit /b 0
set "SIGN_PACKAGE_FILE=%WORKSPACE%\\build_Release\\%SIGN_PACKAGE_NAME%"
signtool verify /pa /q "%SIGN_PACKAGE_FILE%" || exit /b -1
"%WORKSPACE%\\tools\\7z.exe" a %SIGN_PACKAGE_NAME%.pdb.zip %WORKSPACE%\\build_Release\\src\\Release\\*.pdb

IF EXIST ".\\scripts\\breakpad.py" (
    cd %WORKSPACE%\\build_Release\\src\\Release
    python %WORKSPACE%\\scripts\\breakpad.py
    "%WORKSPACE%\\tools\\7z.exe" a %SIGN_PACKAGE_NAME%.sym.zip symbols
    cd %WORKSPACE%
)
'''
                    }
                }

                stage('Archive Artifacts') {
                    steps {
                        archiveArtifacts artifacts: 'build_Release/*.zip,build_Release/*.exe,*.pdb.zip,build_Release/src/Release/*.sym.zip', onlyIfSuccessful: true
                    }
                }
            }
            post {
                success {
                    script {
                        def tagNumb = bat(
                            script: '@git rev-list HEAD --count',
                            returnStdout: true
                        ).trim()
                        if (!(tagNumb ==~ /\d+/)) {
                            error("Failed to resolve Git commit count: ${tagNumb}")
                        }

                        def versionName = "${params.TAG_NAME}.${tagNumb}"
                        writeFile file: 'version.txt', text: "${versionName}-${params.RTYPE}\r\n"

                        if (params.NOTIFY == '1') {
                            try {
                                withCredentials([string(credentialsId: env.FEISHU_WEBHOOK_CRED, variable: 'FEISHU_WEBHOOK')]) {
                                    def packageUrl = "${env.BUILD_URL}artifact/build_Release/${env.SIGN_PACKAGE_NAME}"
                                    def changesUrl = "${env.BUILD_URL}changes"
                                    def cardPayload = [
                                        msg_type: 'interactive',
                                        card    : [
                                            config : [wide_screen_mode: true],
                                            header : [
                                                template: 'green',
                                                title   : [tag: 'plain_text', content: "Windows package succeeded: ${params.APP_NAME} ${versionName}-${params.RTYPE}"]
                                            ],
                                            elements: [
                                                [tag: 'div', text: [tag: 'lark_md', content: """**Job**: ${env.JOB_NAME}
**Build**: #${env.BUILD_NUMBER}
**Branch**: ${params.BRANCH}
**Version**: ${versionName}-${params.RTYPE}
**Platform**: Windows
**Package**: ${env.SIGN_PACKAGE_NAME}"""]],
                                                [tag: 'action', actions: [
                                                    [tag: 'button', text: [tag: 'plain_text', content: 'Build'], type: 'primary', url: env.BUILD_URL],
                                                    [tag: 'button', text: [tag: 'plain_text', content: 'Changes'], type: 'default', url: changesUrl],
                                                    [tag: 'button', text: [tag: 'plain_text', content: 'Package'], type: 'default', url: packageUrl]
                                                ]]
                                            ]
                                        ]
                                    ]
                                    httpRequest(
                                        httpMode: 'POST',
                                        contentType: 'APPLICATION_JSON',
                                        ignoreSslErrors: true,
                                        quiet: false,
                                        requestBody: groovy.json.JsonOutput.toJson(cardPayload),
                                        url: "${FEISHU_WEBHOOK}",
                                        validResponseCodes: '100:399'
                                    )
                                }
                            } catch (err) {
                                echo "Skip Feishu notification: ${err.message}"
                            }
                        }

                        
                    }
                }
            }
        }

        stage('Linux') {
            when {
                beforeAgent true
                expression { params.BUILD_LINUX }
            }
            agent { label 'ubuntu24.04' }
            stages {
                stage('Checkout') {
                    steps {
                        script {
                            if (params.CLEAN_WORKSPACE) {
                                deleteDir()
                            }
                        }
                        checkout([
                            $class: 'GitSCM',
                            branches: [[name: "${params.BRANCH}"]],
                            doGenerateSubmoduleConfigurations: false,
                            extensions: [],
                            userRemoteConfigs: [[credentialsId: 'jenkins', url: "${env.CORE_REPO}"]]
                        ])
                        checkout([
                            $class: 'GitSCM',
                            branches: [[name: "${params.WEB_BRANCH}"]],
                            doGenerateSubmoduleConfigurations: false,
                            extensions: [[$class: 'RelativeTargetDirectory', relativeTargetDir: 'Community']],
                            userRemoteConfigs: [[credentialsId: 'jenkins', url: "${env.COMMUNITY_REPO}"]]
                        ])
                    }
                }

                stage('Sync Web Resources') {
                    steps {
                        sh '''
cd "$WORKSPACE"
rm -rf resources
git reset --hard
if [ "$WEB_SYNC" = "true" ] && [ -f ./scripts/sync_web.sh ]; then
    /bin/bash ./scripts/sync_web.sh "$WEB_BRANCH" || exit 2
fi
'''
                    }
                }

                stage('Build Package') {
                    steps {
                        sh '''
cd "$WORKSPACE"
defult_para_type="Beta"
if [ "$RTYPE" = "Alpha" ] || [ "$RTYPE" = "Dev" ]; then
    defult_para_type="Alpha"
fi
TAGNUMB=$(git rev-list HEAD --count) || exit 2
VERSION="${TAG_NAME}.${TAGNUMB}"
if [ "$SYNCPRESET" = "1" ]; then
    case "$-" in *x*) preset_restore_xtrace=true ;; *) preset_restore_xtrace=false ;; esac
    set +x
    export include_unreleased_models=false
    unset cxy_token
    unset unreleased_models
    if [ "$INCLUDE_UNRELEASED_MODELS" = "true" ]; then
        if [ -z "${CXY_TOKEN:-}" ]; then
            echo "ERROR: CXY_TOKEN is required when INCLUDE_UNRELEASED_MODELS is enabled"
            exit 2
        fi
        if [ -z "${UNRELEASED_MODELS:-}" ]; then
            echo "ERROR: UNRELEASED_MODELS is required when INCLUDE_UNRELEASED_MODELS is enabled"
            exit 2
        fi
        export include_unreleased_models=true
        export cxy_token="$CXY_TOKEN"
        export unreleased_models="$UNRELEASED_MODELS"
    fi
    if [ "$preset_restore_xtrace" = "true" ]; then set -x; fi
    PRESET_PYTHONPATH="$WORKSPACE/.jenkins-python"
    if ! PYTHONPATH="$PRESET_PYTHONPATH" python3 -c 'import appdirs, requests; from PIL import Image'; then
        python3 -m pip install --disable-pip-version-check --upgrade \
            --target "$PRESET_PYTHONPATH" appdirs requests Pillow || exit 2
    fi
    PYTHONPATH="$PRESET_PYTHONPATH" python3 ./scripts/generate_creality_presets.py \
        -b "$defult_para_type" -n "3.0.0" -v "$VERSION" || exit 2
fi

PACKAGE_NAME="${APP_NAME}-V${VERSION}-x86_64-${RTYPE}.AppImage"

rm -f build/*.AppImage
/bin/bash ./scripts/BuildLinux_Package.sh -sir "$VERSION" "$APP_NAME" "$RTYPE" "$SLICER_HEADER" "$REBUILD_DEPS" || exit 2
test -f "build/$PACKAGE_NAME" || exit 2

echo "LINUX_PACKAGE_NAME=$PACKAGE_NAME" > var.prop
echo "PACKAGE_NUMB=$TAGNUMB" >> var.prop
'''
                        script {
                            if (fileExists('var.prop')) {
                                readFile('var.prop').split(/\r?\n/).findAll { it?.trim() }.each { line ->
                                    def idx = line.indexOf('=')
                                    if (idx > 0) {
                                        env."${line.substring(0, idx)}" = line.substring(idx + 1)
                                    }
                                }
                            }
                        }
                    }
                }

                stage('Archive Artifacts') {
                    steps {
                        sh '''
cd "$WORKSPACE"
git log --oneline --since="yesterday" > changes.txt
'''
                        archiveArtifacts artifacts: "build/${env.LINUX_PACKAGE_NAME}", onlyIfSuccessful: true
                    }
                }
            }
            post {
                success {
                    script {
                        writeFile file: 'version.txt', text: "${params.TAG_NAME}.${env.PACKAGE_NUMB}-${params.RTYPE}\n"
                        if (params.NOTIFY == '1') {
                            try {
                                withCredentials([string(credentialsId: env.FEISHU_WEBHOOK_CRED, variable: 'FEISHU_WEBHOOK')]) {
                                    def packageUrl = "${env.BUILD_URL}artifact/build/${env.LINUX_PACKAGE_NAME}"
                                    def changesUrl = "${env.BUILD_URL}changes"
                                    def cardPayload = [
                                        msg_type: 'interactive',
                                        card    : [
                                            config : [wide_screen_mode: true],
                                            header : [
                                                template: 'green',
                                                title   : [tag: 'plain_text', content: "Linux package succeeded: ${params.APP_NAME} ${params.TAG_NAME}.${env.PACKAGE_NUMB}-${params.RTYPE}"]
                                            ],
                                            elements: [
                                                [tag: 'div', text: [tag: 'lark_md', content: """**Job**: ${env.JOB_NAME}
**Build**: #${env.BUILD_NUMBER}
**Branch**: ${params.BRANCH}
**Version**: ${params.TAG_NAME}.${env.PACKAGE_NUMB}-${params.RTYPE}
**Platform**: Linux x86_64 (Ubuntu 24.04)
**Package**: ${env.LINUX_PACKAGE_NAME}"""]],
                                                [tag: 'action', actions: [
                                                    [tag: 'button', text: [tag: 'plain_text', content: 'Build'], type: 'primary', url: env.BUILD_URL],
                                                    [tag: 'button', text: [tag: 'plain_text', content: 'Changes'], type: 'default', url: changesUrl],
                                                    [tag: 'button', text: [tag: 'plain_text', content: 'Package'], type: 'default', url: packageUrl]
                                                ]]
                                            ]
                                        ]
                                    ]
                                    httpRequest(
                                        httpMode: 'POST',
                                        contentType: 'APPLICATION_JSON',
                                        ignoreSslErrors: true,
                                        quiet: false,
                                        requestBody: groovy.json.JsonOutput.toJson(cardPayload),
                                        url: "${FEISHU_WEBHOOK}",
                                        validResponseCodes: '100:399'
                                    )
                                }
                            } catch (err) {
                                echo "Skip Feishu notification: ${err.message}"
                            }
                        }
                    }
                }
            }
        }

        stage('Flatpak') {
            when {
                beforeAgent true
                expression { params.BUILD_FLATPAK_X86_64 || params.BUILD_FLATPAK_ARM64 }
            }
            agent { label "${params.BUILD_FLATPAK_X86_64 ? 'ubuntu2404' : 'm4_pro'}" }
            steps {
                script {
                    buildFlatpakPackages()
                }
            }
        }

        stage('macOS') {
            when {
                expression { params.BUILD_MAC_X86 || params.BUILD_MAC_UNIVERSAL || params.BUILD_MAC_ARM }
            }
            parallel {
                stage('macOS on Intel') {
                    when {
                        beforeAgent true
                        expression { params.BUILD_MAC_X86 }
                    }
                    agent { label 'mac_virt' }
                    environment {
                        QT5_DIR = '/Users/cxsw_imac2/Qt/5.15.2/clang_64/'
                        MAC_X86_KEYCHAIN_PATH = '/Users/creality/Library/Keychains/login.keychain-db'
                        MAC_X86_PYTHON_ACTIVATE = '/Users/creality/python3/bin/activate'
                        MAC_X86_DEPS_ENV_DIR = '/Users/creality/Orca_work/dep_x86_64_wx_3_3'
                        MAC_X86_NODE_PATH = '/Users/creality/.nvm/versions/node/v22.16.0/bin'
                        MAC_X86_CMAKE_BIN = '/Applications/CMake.app/Contents/bin'
                    }
                    stages {
                        stage('Checkout') {
                            steps {
                                checkoutMacSources()
                            }
                        }
                        stage('Build') {
                            steps {
                                buildMacPackage('x86_64')
                            }
                        }
                        stage('Archive Artifacts') {
                            steps {
                                archiveMacPackage('x86_64')
                            }
                        }
                    }
                    post {
                        success {
                            notifyMacPackage('x86_64')
                        }
                    }
                }

                stage('macOS Universal') {
                    when {
                        beforeAgent true
                        expression { params.BUILD_MAC_UNIVERSAL }
                    }
                    agent { label 'm4_pro' }
                    stages {
                        stage('Checkout') {
                            steps {
                                checkoutMacSources()
                            }
                        }
                        stage('Build') {
                            steps {
                                buildMacPackage('universal')
                            }
                        }
                        stage('Archive Artifacts') {
                            steps {
                                archiveMacPackage('universal')
                            }
                        }
                    }
                    post {
                        success {
                            notifyMacPackage('universal')
                        }
                    }
                }

                stage('macOS arm64') {
                    when {
                        beforeAgent true
                        expression { params.BUILD_MAC_ARM }
                    }
                    agent { label 'mac_m2' }
                    environment {
                        MAC_ARM_KEYCHAIN_PATH = '/Users/qprj/Library/Keychains/login.keychain-db'
                        MAC_ARM_DEPS_ENV_DIR = '/Users/qprj/work/DEPS_LIB_DIR_WX_3_3'
                        MAC_ARM_EXTRA_PATH = '/opt/homebrew/bin:/opt/homebrew/opt/node@20/bin:/Users/qprj/breakpad/breakpad/src/tools/mac/dump_syms/build/Release/dump_syms:/Users/qprj/breakpad/breakpad/src/processor/minidump_stackwalk'
                    }
                    stages {
                        stage('Checkout') {
                            steps {
                                script {
                                    if (params.CLEAN_WORKSPACE) {
                                        deleteDir()
                                    }
                                }
                                checkout([
                                    $class: 'GitSCM',
                                    branches: [[name: "${params.BRANCH}"]],
                                    doGenerateSubmoduleConfigurations: false,
                                    extensions: [],
                                    userRemoteConfigs: [[credentialsId: 'jenkins', url: "${env.CORE_REPO}"]]
                                ])
                                checkout([
                                    $class: 'GitSCM',
                                    branches: [[name: "${params.WEB_BRANCH}"]],
                                    doGenerateSubmoduleConfigurations: false,
                                    extensions: [[$class: 'RelativeTargetDirectory', relativeTargetDir: 'Community']],
                                    userRemoteConfigs: [[credentialsId: 'jenkins', url: "${env.COMMUNITY_REPO}"]]
                                ])
                            }
                        }

                        stage('Build') {
                            steps {
                                script {
                                    def macArmScript = '''
echo ${TAG_NAME}
security unlock-keychain "-p" "${MAC_KEYCHAIN_PASSWORD}" "${MAC_KEYCHAIN_PATH}"
TAGNUMB=`git rev-list HEAD --count`
export PATH="${MAC_EXTRA_PATH}:$PATH"
export DEPS_ENV_DIR="${MAC_DEPS_ENV_DIR}"
cd "$WORKSPACE"
defult_para_type="Beta"
if [ "$RTYPE" = "Alpha" ] || [ "$RTYPE" = "Dev" ]; then
    defult_para_type="Alpha"
fi
chmod +x "$(pwd)/resources"
rm -rf "$(pwd)/resources"
git reset --hard
web_file="./scripts/sync_web.sh"
if [ -f "$web_file" ] && [ "$WEB_SYNC" = "true" ]; then
    /bin/sh "$web_file" "$WEB_BRANCH" || exit -2
fi
if [ "$SYNCPRESET" = "1" ]; then
    case "$-" in *x*) preset_restore_xtrace=true ;; *) preset_restore_xtrace=false ;; esac
    set +x
    export include_unreleased_models=false
    unset cxy_token
    unset unreleased_models
    if [ "$INCLUDE_UNRELEASED_MODELS" = "true" ]; then
        if [ -z "${CXY_TOKEN:-}" ]; then
            echo "ERROR: CXY_TOKEN is required when INCLUDE_UNRELEASED_MODELS is enabled"
            exit 2
        fi
        if [ -z "${UNRELEASED_MODELS:-}" ]; then
            echo "ERROR: UNRELEASED_MODELS is required when INCLUDE_UNRELEASED_MODELS is enabled"
            exit 2
        fi
        export include_unreleased_models=true
        export cxy_token="$CXY_TOKEN"
        export unreleased_models="$UNRELEASED_MODELS"
    fi
    if [ "$preset_restore_xtrace" = "true" ]; then set -x; fi
    /usr/bin/python3 ./scripts/generate_creality_presets.py -b "$defult_para_type" -n "3.0.0" -v "${TAG_NAME}.${TAGNUMB}" || exit -2
fi
export SLICER_BUILD_TARGET=all
export SLICER_CMAKE_GENERATOR=Ninja
export DEPS_CMAKE_GENERATOR=Ninja
rm -f build_arm64/*.tar.gz
rm -f build_arm64/*.dmg
/bin/bash ./scripts/build_package_macos.sh ${TAG_NAME}.${TAGNUMB} ${APP_NAME} ${RTYPE} ${SLICER_HEADER} || exit -2
echo "${TAG_NAME}.${TAGNUMB}" > mac-version.txt
'''

                                    withCredentials([string(credentialsId: 'mac-arm-keychain-password', variable: 'MAC_KEYCHAIN_PASSWORD')]) {
                                        withEnv([
                                            "MAC_KEYCHAIN_PATH=${env.MAC_ARM_KEYCHAIN_PATH}",
                                            "MAC_DEPS_ENV_DIR=${env.MAC_ARM_DEPS_ENV_DIR}",
                                            "MAC_EXTRA_PATH=${env.MAC_ARM_EXTRA_PATH}",
                                            "REBUILD_DEPS=${params.REBUILD_DEPS ? 'true' : 'false'}"
                                        ]) {
                                            sh macArmScript
                                        }
                                    }
                                }
                            }
                        }

                        stage('Archive Artifacts') {
                            steps {
                                archiveMacPackage('arm64')
                            }
                        }
                    }
                    post {
                        success {
                            notifyMacPackage('arm64')
                        }
                    }
                }
            }
        }
    }

    post {
        always {
            script {
                def enabledPlatforms = []
                if (params.BUILD_WIN) {
                    enabledPlatforms << 'Windows'
                }
                if (params.BUILD_LINUX) {
                    enabledPlatforms << 'Linux x86_64 (Ubuntu 24.04)'
                }
                if (params.BUILD_FLATPAK_X86_64) {
                    enabledPlatforms << 'Flatpak x86_64'
                }
                if (params.BUILD_FLATPAK_ARM64) {
                    enabledPlatforms << 'Flatpak ARM64'
                }
                if (params.BUILD_MAC_X86) {
                    enabledPlatforms << 'macOS x86_64'
                }
                if (params.BUILD_MAC_UNIVERSAL) {
                    enabledPlatforms << 'macOS universal (x86_64 + arm64)'
                }
                if (params.BUILD_MAC_ARM) {
                    enabledPlatforms << 'macOS arm64'
                }
                def platformSummary = enabledPlatforms ? enabledPlatforms.join(', ') : 'none'
                def finalStatus = currentBuild.currentResult ?: 'UNKNOWN'

                if (params.NOTIFY == '1') {
                    try {
                        withCredentials([string(credentialsId: env.FEISHU_WEBHOOK_CRED, variable: 'FEISHU_WEBHOOK')]) {
                            def headerTemplate = finalStatus == 'SUCCESS' ? 'green' : (finalStatus == 'FAILURE' ? 'red' : 'orange')
                            def cardPayload = [
                                msg_type: 'interactive',
                                card    : [
                                    config : [wide_screen_mode: true],
                                    header : [
                                        template: headerTemplate,
                                        title   : [tag: 'plain_text', content: "Jenkins pipeline finished: ${env.JOB_NAME}"]
                                    ],
                                    elements: [
                                        [tag: 'div', text: [tag: 'lark_md', content: """**Status**: ${finalStatus}
**Build**: #${env.BUILD_NUMBER}
**Platforms**: ${platformSummary}
**Branch**: ${params.BRANCH}
**Trigger**: ${currentBuild.getBuildCauses().collect { it.shortDescription }.join('; ')}"""]],
                                        [tag: 'action', actions: [
                                            [tag: 'button', text: [tag: 'plain_text', content: 'Build'], type: 'primary', url: env.BUILD_URL],
                                            [tag: 'button', text: [tag: 'plain_text', content: 'Changes'], type: 'default', url: "${env.BUILD_URL}changes"]
                                        ]]
                                    ]
                                ]
                            ]
                            httpRequest(
                                httpMode: 'POST',
                                contentType: 'APPLICATION_JSON',
                                ignoreSslErrors: true,
                                quiet: false,
                                requestBody: groovy.json.JsonOutput.toJson(cardPayload),
                                url: "${FEISHU_WEBHOOK}",
                                validResponseCodes: '100:399'
                            )
                        }
                    } catch (err) {
                        echo "Skip final Feishu notification: ${err.message}"
                    }
                }

            }
        }
    }
}

// Use the same Git revisions on both agents without stashing the entire source tree.
def checkoutFlatpakSources(String coreRef, String webRef) {
    def refs = [:]
    dir('src') {
        checkout([$class: 'GitSCM', branches: [[name: coreRef]],
                  userRemoteConfigs: [[credentialsId: 'jenkins', url: env.CORE_REPO]]])
        refs.core = sh(script: 'git rev-parse HEAD', returnStdout: true).trim()
        if (params.WEB_SYNC) {
            dir('Community') {
                checkout([$class: 'GitSCM', branches: [[name: webRef]],
                          userRemoteConfigs: [[credentialsId: 'jenkins', url: env.COMMUNITY_REPO]]])
                refs.web = sh(script: 'git rev-parse HEAD', returnStdout: true).trim()
            }
        }
    }
    return refs
}

def buildFlatpakPackages() {
    dir('flatpak-ci') {
        deleteDir()
        try {
            def refs = checkoutFlatpakSources(params.BRANCH.trim(), params.WEB_BRANCH.trim())
            if (params.BUILD_FLATPAK_X86_64 && params.BUILD_FLATPAK_ARM64) {
                parallel(
                    'Flatpak x86_64': { packageFlatpak('x86_64') },
                    'Flatpak ARM64': {
                        node('m4_pro') {
                            dir('flatpak-ci') {
                                deleteDir()
                                try {
                                    checkoutFlatpakSources(refs.core, refs.web)
                                    packageFlatpak('aarch64')
                                } finally {
                                    deleteDir()
                                }
                            }
                        }
                    }
                )
            } else {
                packageFlatpak(params.BUILD_FLATPAK_ARM64 ? 'aarch64' : 'x86_64')
            }
        } finally {
            deleteDir()
        }
    }
}

def packageFlatpak(String arch) {
    def count = sh(script: 'git -C src rev-list HEAD --count', returnStdout: true).trim()
    def version = "${params.TAG_NAME.trim()}.${count}"
    def bundle = "${params.APP_NAME}-V${version}-linux-${arch}-${params.RTYPE}.flatpak"
    dir('src') {
        withEnv(["VERSION=${version}", "FLATPAK_ARCH=${arch}", 'KEEP_LIMA_RUNNING=0']) {
            sh '''#!/bin/bash
set -eo pipefail
if [ "$FLATPAK_ARCH" = aarch64 ]; then
    export PATH="/opt/homebrew/bin:/opt/homebrew/opt/node@20/bin:/usr/local/bin:$PATH"
    if [ -f "$HOME/python3/bin/activate" ]; then source "$HOME/python3/bin/activate"; fi
fi
if [ "$WEB_SYNC" = true ]; then
    bash scripts/sync_web.sh "$WEB_BRANCH"
fi
defult_para_type=Beta
if [ "$RTYPE" = Alpha ] || [ "$RTYPE" = Dev ]; then defult_para_type=Alpha; fi
if [ "$SYNCPRESET" = "1" ]; then
    case "$-" in *x*) preset_restore_xtrace=true ;; *) preset_restore_xtrace=false ;; esac
    set +x
    export include_unreleased_models=false
    unset cxy_token
    unset unreleased_models
    if [ "$INCLUDE_UNRELEASED_MODELS" = "true" ]; then
        if [ -z "${CXY_TOKEN:-}" ]; then
            echo "ERROR: CXY_TOKEN is required when INCLUDE_UNRELEASED_MODELS is enabled"
            exit 2
        fi
        if [ -z "${UNRELEASED_MODELS:-}" ]; then
            echo "ERROR: UNRELEASED_MODELS is required when INCLUDE_UNRELEASED_MODELS is enabled"
            exit 2
        fi
        export include_unreleased_models=true
        export cxy_token="$CXY_TOKEN"
        export unreleased_models="$UNRELEASED_MODELS"
    fi
    if [ "$preset_restore_xtrace" = "true" ]; then set -x; fi
    PRESET_PYTHONPATH="$PWD/.jenkins-python"
    if ! PYTHONPATH="$PRESET_PYTHONPATH" python3 -c 'import appdirs, requests; from PIL import Image'; then
        python3 -m pip install --disable-pip-version-check --upgrade \
            --target "$PRESET_PYTHONPATH" appdirs requests Pillow || exit 2
    fi
    PYTHONPATH="$PRESET_PYTHONPATH" python3 ./scripts/generate_creality_presets.py \
        -b "$defult_para_type" -n "3.0.0" -v "$VERSION" || exit 2
fi
'''
            // Both manifest modules import the entire checkout.
            dir('Community') { deleteDir() }
            dir('.jenkins-python') { deleteDir() }
            dir('.git') { deleteDir() }
            if (arch == 'aarch64') {
                sh '''#!/bin/bash
export PATH="/opt/homebrew/bin:$PATH"
exec bash scripts/build_flatpak_arm_lima.sh "$VERSION" "$APP_NAME" "$RTYPE"
'''
            } else {
                sh '''#!/bin/bash
set -e
test "$(uname -m)" = x86_64
bash scripts/build_flatpak_linux.sh "$VERSION" "$APP_NAME" "$RTYPE" "$PWD/../build"
'''
            }
        }
    }
    dir(arch == 'aarch64' ? 'src/build' : 'build') {
        archiveArtifacts artifacts: bundle, fingerprint: true
    }
}

def checkoutMacSources() {
    if (params.CLEAN_WORKSPACE) {
        deleteDir()
    }
    checkout([
        $class: 'GitSCM',
        branches: [[name: "${params.BRANCH}"]],
        doGenerateSubmoduleConfigurations: false,
        extensions: [],
        userRemoteConfigs: [[credentialsId: 'jenkins', url: "${env.CORE_REPO}"]]
    ])
    checkout([
        $class: 'GitSCM',
        branches: [[name: "${params.WEB_BRANCH}"]],
        doGenerateSubmoduleConfigurations: false,
        extensions: [[$class: 'RelativeTargetDirectory', relativeTargetDir: 'Community']],
        userRemoteConfigs: [[credentialsId: 'jenkins', url: "${env.COMMUNITY_REPO}"]]
    ])
}

def buildMacPackage(String arch) {
    def keychainCred = 'mac-x86-keychain-password'
    if (arch == 'universal' && env.MAC_UNIVERSAL_KEYCHAIN_CRED) {
        keychainCred = env.MAC_UNIVERSAL_KEYCHAIN_CRED
    }
    withCredentials([string(credentialsId: keychainCred, variable: 'MAC_KEYCHAIN_PASSWORD')]) {
        withEnv(["MAC_PACKAGE_ARCH=${arch}", "REBUILD_DEPS=${params.REBUILD_DEPS}"]) {
            sh '''
if [ "$MAC_PACKAGE_ARCH" = "universal" ]; then
    export PATH="/opt/homebrew/bin:/opt/homebrew/opt/node@20/bin:/Applications/CMake.app/Contents/bin:/usr/local/bin:$PATH"
    keychain="${MAC_UNIVERSAL_KEYCHAIN_PATH:-$HOME/Library/Keychains/login.keychain-db}"
    python_activate="${MAC_UNIVERSAL_PYTHON_ACTIVATE:-$HOME/python3/bin/activate}"
    if [ -f "$python_activate" ]; then
        source "$python_activate"
    fi
else
    export PATH="$MAC_X86_NODE_PATH:$MAC_X86_CMAKE_BIN:/usr/local/bin/:$PATH"
    keychain="$MAC_X86_KEYCHAIN_PATH"
    source "$MAC_X86_PYTHON_ACTIVATE"
fi
security unlock-keychain -p "$MAC_KEYCHAIN_PASSWORD" "$keychain"
TAGNUMB=$(git rev-list HEAD --count)
cd "$WORKSPACE"
defult_para_type="Beta"
if [ "$RTYPE" = "Alpha" ] || [ "$RTYPE" = "Dev" ]; then
    defult_para_type="Alpha"
fi
chmod +x "$(pwd)/resources"
rm -rf "$(pwd)/resources"
git reset --hard
web_file="./scripts/sync_web.sh"
if [ -f "$web_file" ] && [ "$WEB_SYNC" = "true" ]; then
    chmod +x "$web_file"
    "$web_file" "$WEB_BRANCH" || exit -2
fi
if [ "$SYNCPRESET" = "1" ]; then
    case "$-" in *x*) preset_restore_xtrace=true ;; *) preset_restore_xtrace=false ;; esac
    set +x
    export include_unreleased_models=false
    unset cxy_token
    unset unreleased_models
    if [ "$INCLUDE_UNRELEASED_MODELS" = "true" ]; then
        if [ -z "${CXY_TOKEN:-}" ]; then
            echo "ERROR: CXY_TOKEN is required when INCLUDE_UNRELEASED_MODELS is enabled"
            exit 2
        fi
        if [ -z "${UNRELEASED_MODELS:-}" ]; then
            echo "ERROR: UNRELEASED_MODELS is required when INCLUDE_UNRELEASED_MODELS is enabled"
            exit 2
        fi
        export include_unreleased_models=true
        export cxy_token="$CXY_TOKEN"
        export unreleased_models="$UNRELEASED_MODELS"
    fi
    if [ "$preset_restore_xtrace" = "true" ]; then set -x; fi
    python3 ./scripts/generate_creality_presets.py -b "$defult_para_type" -n "3.0.0" -v "${TAG_NAME}.${TAGNUMB}" || exit -2
fi
export SLICER_BUILD_TARGET=all
export SLICER_CMAKE_GENERATOR=Ninja
export DEPS_CMAKE_GENERATOR=Ninja
version="$TAG_NAME.$TAGNUMB"
if [ "$MAC_PACKAGE_ARCH" = "universal" ]; then
    # Each slice uses its own workspace deps unless the node provides a cache.
    ARCH=x86_64 DEPS_ENV_DIR="${MAC_UNIVERSAL_X86_DEPS_DIR:-}" MACOS_SLICE_ONLY=1 /bin/bash ./scripts/build_package_macos.sh "$version" "$APP_NAME" "$RTYPE" "$SLICER_HEADER" || exit 1
    ARCH=arm64 DEPS_ENV_DIR="${MAC_UNIVERSAL_ARM_DEPS_DIR:-}" MACOS_SLICE_ONLY=1 /bin/bash ./scripts/build_package_macos.sh "$version" "$APP_NAME" "$RTYPE" "$SLICER_HEADER" || exit 1
    python3 ./scripts/package_macos_universal.py "$APP_NAME" "$version" "$RTYPE" || exit 1
else
    ARCH=x86_64 DEPS_ENV_DIR="$MAC_X86_DEPS_ENV_DIR" MACOS_SLICE_ONLY=0 /bin/bash ./scripts/build_package_macos.sh "$version" "$APP_NAME" "$RTYPE" "$SLICER_HEADER" || exit 1
fi
echo "$version" > mac-version.txt
'''
        }
    }
}

def archiveMacPackage(String arch) {
    def version = readFile('mac-version.txt').trim()
    def base = "build_${arch}/${params.APP_NAME}-${version}-macx-${arch}-${params.RTYPE}"
    def artifacts = ["${base}.dmg", "${base}.sym.tar.gz", "${base}.dSYM.tar.gz"]
    artifacts.each { path ->
        if (!fileExists(path)) {
            error("Missing macOS artifact: ${path}")
        }
    }
    archiveArtifacts artifacts: artifacts.join(','), onlyIfSuccessful: true
    sh 'git log --oneline --since="yesterday" > changes.txt'
}

def notifyMacPackage(String arch) {
    def version = readFile('mac-version.txt').trim()
    writeFile file: 'version.txt', text: "${version}-${params.RTYPE}\n"
    if (params.NOTIFY == '1') {
        try {
            withCredentials([string(credentialsId: env.FEISHU_WEBHOOK_CRED, variable: 'FEISHU_WEBHOOK')]) {
                def name = "${params.APP_NAME}-${version}-macx-${arch}-${params.RTYPE}.dmg"
                def packageUrl = "${env.BUILD_URL}artifact/build_${arch}/${name}"
                def changesUrl = "${env.BUILD_URL}changes"
                def cardPayload = [
                    msg_type: 'interactive',
                    card    : [
                        config : [wide_screen_mode: true],
                        header : [
                            template: 'green',
                            title   : [tag: 'plain_text', content: "macOS ${arch} package succeeded: ${params.APP_NAME} ${version}-${params.RTYPE}"]
                        ],
                        elements: [
                            [tag: 'div', text: [tag: 'lark_md', content: """**Job**: ${env.JOB_NAME}
**Build**: #${env.BUILD_NUMBER}
**Branch**: ${params.BRANCH}
**Version**: ${version}-${params.RTYPE}
**Platform**: macOS ${arch}
**Package**: ${name}"""]],
                            [tag: 'action', actions: [
                                [tag: 'button', text: [tag: 'plain_text', content: 'Build'], type: 'primary', url: env.BUILD_URL],
                                [tag: 'button', text: [tag: 'plain_text', content: 'Changes'], type: 'default', url: changesUrl],
                                [tag: 'button', text: [tag: 'plain_text', content: arch], type: 'default', url: packageUrl]
                            ]]
                        ]
                    ]
                ]
                httpRequest(
                    httpMode: 'POST',
                    contentType: 'APPLICATION_JSON',
                    ignoreSslErrors: true,
                    quiet: false,
                    requestBody: groovy.json.JsonOutput.toJson(cardPayload),
                    url: "${FEISHU_WEBHOOK}",
                    validResponseCodes: '100:399'
                )
            }
        } catch (err) {
            echo "Skip Feishu notification: ${err.message}"
        }
    }
}
