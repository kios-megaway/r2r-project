// Configure these Linux agent labels and a GitHub SCM/webhook in Jenkins.
pipeline {
    agent none
    options { timestamps(); disableConcurrentBuilds() }
    stages {
        stage('Runtime release gates') {
            matrix {
                axes { axis { name 'TARGET_ARCH'; values 'x86_64', 'aarch64' } }
                agent { label "linux-${TARGET_ARCH}" }
                stages {
                    stage('Checkout') {
                        steps {
                            checkout scm
                        }
                    }
                    stage('Build and verify') {
                        steps {
                            sh 'bash scripts/release_gate.sh'
                        }
                    }
                }
                post {
                    always {
                        junit testResults: 'artifacts/release-*/logs/ctest.xml', allowEmptyResults: false
                        archiveArtifacts artifacts: 'artifacts/release-*/logs/**', allowEmptyArchive: true
                    }
                }
            }
        }
    }
}
