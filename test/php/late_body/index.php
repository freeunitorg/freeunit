<?php
sleep((int) ($_SERVER["HTTP_X_DELAY"] ?? 0));
echo "late";
