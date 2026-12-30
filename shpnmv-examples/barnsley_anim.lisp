#!/usr/bin/env -S sbcl --script

(defun emit-pbm (grid w h)
  (format t "P1~%~D ~D~%" w h)
  (dotimes (py h)
    (dotimes (px w)
      (princ (aref grid py px)))
    (terpri))
  (finish-output))

(defun render-fern (w h steps frame-step delay)
  (let ((grid (make-array (list h w) :element-type 'bit :initial-element 0))
        (x 0.0d0)
        (y 0.0d0))
    (dotimes (i steps)
      ;; Naechste affine Transformation anhand der Wahrscheinlichkeit waehlen
      (let ((r (random 1.0d0))
            (nx 0.0d0)
            (ny 0.0d0))
        (cond
          ((< r 0.01d0)
           (setf nx 0.0d0
                 ny (* 0.16d0 y)))
          ((< r 0.86d0)
           (setf nx (+ (* 0.85d0 x) (* 0.04d0 y))
                 ny (+ (* -0.04d0 x) (* 0.85d0 y) 1.6d0)))
          ((< r 0.93d0)
           (setf nx (- (* 0.20d0 x) (* 0.26d0 y))
                 ny (+ (* 0.23d0 x) (* 0.22d0 y) 1.6d0)))
          (t
           (setf nx (+ (* -0.15d0 x) (* 0.28d0 y))
                 ny (+ (* 0.26d0 x) (* 0.24d0 y) 0.44d0))))
        (setf x nx
              y ny)

        (let ((px (floor (* (/ (+ x 2.5d0) 5.2d0) (1- w))))
              (py (floor (- (1- h) (* (/ y 10.2d0) (1- h))))))
          (when (and (>= px 0) (< px w) (>= py 0) (< py h))
            (setf (aref grid py px) 1))))

      ;; Zwischendurch ein Frame ausgeben, damit man das Wachstum sieht
      (when (zerop (mod (1+ i) frame-step))
        (emit-pbm grid w h)
        (sleep delay)))

    ;; Letztes Bild sicherheitshalber ausgeben
    (emit-pbm grid w h)))

;; 100.000 Punkte, alle 1.500 Punkte ein Frame, 0.04 s Pause (~2,7 Sekunden Demo)
(render-fern 400 600 300000 1500 0.04)

