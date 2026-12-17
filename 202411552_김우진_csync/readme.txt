사용 전, 다음의 명령어를 한 번 실행한 후 실행해야 합니다.

==================================== 명령어 ====================================
sudo apt update
sudo apt install -y build-essential cmake ninja-build libxxhash-dev libssl-dev
================================================================================

!주의!
ubuntu 26.04 LTS버전에서 작성되었습니다.
ninja가 없어 빌드할 수 없다면 터미널에 

"sudo apt update && sudo apt install ninja-build"

를 입력해 설치해주세요.

혹여 사용하고 있는 ubuntu가 glibc에 pthread, rt가 통합되어있지 않은 오래된 버전이라면
동봉된 "CMakeLists-for_old_ubuntu"를 이용해 CMake를 실행해 주세요.

빌드 이후

./build/csync 혹은 ./build/csync -h 혹은 ./build/csync --help로 사용 가이드를 받을 수 있습니다.

./scripts/<script_name> ./build/csync 로 준비된 테스트용 bash 스크립트들을 사용할 수 있습니다.
권한 문제가 발생할 경우 scripts 에서 chmod +x <script_name>으로 권한을 조정해주세요.
