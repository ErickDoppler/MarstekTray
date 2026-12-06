plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

android {
    namespace = "io.github.erickdoppler.marstektray"
    compileSdk = 34

    defaultConfig {
        applicationId = "io.github.erickdoppler.marstektray"
        minSdk = 28          // Android 9
        targetSdk = 34
        versionCode = 10301
        versionName = "1.3.1"
    }

    buildTypes {
        release {
            isMinifyEnabled = true
            isShrinkResources = true
            proguardFiles(getDefaultProguardFile("proguard-android-optimize.txt"), "proguard-rules.pro")
            // Signed with the local debug key until a real release key is set up.
            signingConfig = signingConfigs.getByName("debug")
        }
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    kotlinOptions {
        jvmTarget = "17"
    }
}
// No library dependencies: platform APIs only (JobScheduler, BluetoothGatt, DatagramSocket).
