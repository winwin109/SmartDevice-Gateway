CREATE DATABASE IF NOT EXISTS smart_device
    DEFAULT CHARACTER SET utf8mb4;

USE smart_device;

-- DATETIME does not perform time zone conversion. Write and query all timestamps in UTC.
CREATE TABLE IF NOT EXISTS devices (
    device_id INT UNSIGNED NOT NULL,
    first_seen DATETIME(3) NOT NULL,
    last_seen DATETIME(3) NOT NULL,
    PRIMARY KEY (device_id)
) ENGINE=InnoDB DEFAULT CHARACTER SET=utf8mb4;

CREATE TABLE IF NOT EXISTS device_reports (
    report_id BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
    device_id INT UNSIGNED NOT NULL,
    payload JSON NOT NULL,
    report_time DATETIME(3) NOT NULL,
    PRIMARY KEY (report_id),
    KEY idx_device_reports_device_time (device_id, report_time),
    CONSTRAINT fk_device_reports_device
        FOREIGN KEY (device_id) REFERENCES devices (device_id)
        ON DELETE RESTRICT
) ENGINE=InnoDB DEFAULT CHARACTER SET=utf8mb4;
